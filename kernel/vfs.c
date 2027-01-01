// kernel/vfs.c
//
// VFS genérico: mount table plana, lookup recursivo, symlinks,
// namespace ops, devfs, fds por proceso. NO conoce implementaciones
// concretas de FS; cada FS provee sus vfs_fs_ops y las registra con
// vfs_mount().
//
// tarfs, fat32, devfs y futuros FS viven en sus propios ficheros.
// vfs_init() solo monta tarfs en / y devfs en /dev, y delega todo el
// resto.

#include "random.h"
#include "vfs.h"
#include "fuse.h"
#include "tmpfs.h"
#include "net/inet_socket.h"
#include "unix_socket.h"
#include "memfd.h"
#include "sched.h"
#include "pipe.h"
#include "usb/usb_hid.h"
#include "part.h"
#include "block.h" // [FIX] devfs: blk_lookup, blk_count, blk_get_by_index
#include "cpu.h"
#include "devtmpfs.h"
#include "evdev.h"
#include "drm/drm.h"
#include "dma_user.h"
#include "gfx/winsrv.h"
#include "heap.h"
#include "input_proxy.h"
#include "gpu_proxy.h"
#include "irq_user.h"
#include "msi_user.h"
#include "block_proxy.h"
#include "usb/usb_proxy.h"
#include "klog.h"
#include "mutex.h"
#include "net/net_proxy.h"
#include "pf.h"
#include "process.h"
#include "procfs.h"
#include "pty.h"
#include "rtc.h"
#include "serial.h"
#include "spinlock.h"
#include "string.h"
#include "syscall.h"
#include "sysfs.h"
#include "tarfs.h" // solo por tarfs_get_vfs_ops()
#include "tmpfs.h"
void ext2_refresh_node(vfs_node_t *n);
#include "tty.h"
#include "uaccess.h"
#include <stddef.h>

// ===========================================================================
// Consola: stdin/stdout/stderr
//
// El nodo consola delega TODO en tty_console(). La lógica de blocking,
// ring buffer, canonical, echo, ioctl y poll vive en tty.c.
// ===========================================================================
static int64_t console_vfs_read(vfs_node_t *node, uint64_t offset, size_t size,
                                void *buf) {
  (void)node;
  return tty_read(tty_console(), offset, size, buf);
}

static int64_t console_vfs_write(vfs_node_t *node, uint64_t offset, size_t size,
                                 const void *buf) {
  (void)node;
  return tty_write(tty_console(), offset, size, buf);
}

static int console_vfs_poll(vfs_node_t *node, short events) {
  (void)node;
  return tty_poll(tty_console(), events);
}

static int64_t console_vfs_ioctl(vfs_node_t *node, unsigned long req,
                                 uint64_t arg) {
  (void)node;
  return tty_ioctl(tty_console(), req, arg);
}

static vfs_ops_t console_ops = {
    .read = console_vfs_read,
    .write = console_vfs_write,
    .open = NULL,
    .close = NULL,
    .readable = NULL,
    .poll = console_vfs_poll,
    .ioctl = console_vfs_ioctl,
};

static vfs_node_t stdin_node;
static vfs_node_t stdout_node;
static vfs_node_t stderr_node;

// ===========================================================================
// Mount table
// ===========================================================================
// Espacios de montaje: cada uno tiene su propia tabla. Todos los procesos usan
// la inicial salvo los que hacen unshare/clone(CLONE_NEWNS) (bubblewrap/Flatpak,
// sandbox de apps).
struct vfs_mnt_ns {
  struct vfs_mount *mounts;
  int refs;            // procesos que la usan
  void *owner;         // user_ns que la creo (NULL = la inicial)
  struct vfs_mnt_ns *next;
};

struct vfs_mount {
  char path[VFS_PATH_MAX];
  vfs_fs_ops_t *ops;
  void *fs_priv;
  int is_bind;
  unsigned long mflags; // VFS_MS_*
  size_t len;           // strlen(path), al dia bajo g_mounts_lock
  vfs_lookup_ex_fn lookup_ex;
  char bind_source[VFS_PATH_MAX]; // solo informativo (/proc/mounts)
  // Directorio (o fichero) del FS que se ve en `path`: "" = la raiz del FS. Un
  // bind es el mismo (ops, fs_priv) con otro `root`, asi sigue valido aunque el
  // origen se mueva (pivot_root) o se desmonte.
  char root[VFS_PATH_MAX];
  uint8_t private_fs;   // FS creado en un espacio privado: se libera con su ultimo mount
  uint8_t inherited;    // copiado al crear el espacio
  uint32_t locked;      // ro/nosuid/nodev/noexec que un userns no puede quitar
  // Bind de un fichero de tmpfs: sujeta el inodo, como Linux, para que se siga
  // viendo aunque borren el origen (bubblewrap --ro-bind-data hace eso).
  vfs_node_t *pin;
  struct vfs_mount *next;
};

static struct vfs_mnt_ns g_init_ns = {.refs = 1};
static struct vfs_mnt_ns *g_ns_list = &g_init_ns;
static spinlock_t g_mounts_lock;

static inline struct vfs_mnt_ns *cur_ns(void) {
  process_t *p = process_current();
  return (p && p->mntns) ? (struct vfs_mnt_ns *)p->mntns : &g_init_ns;
}
// La tabla de mounts del proceso actual.
#define NS_MOUNTS (cur_ns()->mounts)

// ¿Queda algun mount (en cualquier espacio) de este FS? (con g_mounts_lock)
static int fs_referenced(const vfs_fs_ops_t *ops, const void *priv) {
  for (struct vfs_mnt_ns *ns = g_ns_list; ns; ns = ns->next)
    for (struct vfs_mount *m = ns->mounts; m; m = m->next)
      if (m->ops == ops && m->fs_priv == priv)
        return 1;
  return 0;
}

// ===========================================================================
// Normalización de paths
//
// Colapsa //, elimina ".", resuelve ".." subiendo un nivel (sin pasar
// de "/"). Resultado siempre empieza por '/', no termina por '/' salvo
// que sea exactamente "/".
// ===========================================================================
static int normalize_path(const char *in, char *out, size_t outlen) {
  if (!in || !out || outlen < 2)
    return -EINVAL;

  // Lo normal: ya viene limpia y basta copiarla.
  if (in[0] == '/') {
    size_t i = 0;
    for (; i < outlen; i++) {
      char c = in[i];
      out[i] = c;
      if (!c)
        return 0;
      if (c == '/') {
        char n = in[i + 1];
        if (n == '/' || (!n && i) ||
            (n == '.' && (!in[i + 2] || in[i + 2] == '/' ||
                          (in[i + 2] == '.' && (!in[i + 3] || in[i + 3] == '/')))))
          break;
      }
    }
  }

  const char *p = in;
  while (*p == '/')
    p++;

  size_t o = 0;
  out[o++] = '/';

  while (*p) {
    const char *seg = p;
    while (*p && *p != '/')
      p++;
    size_t seglen = (size_t)(p - seg);
    while (*p == '/')
      p++;

    if (seglen == 0)
      continue;
    if (seglen == 1 && seg[0] == '.')
      continue;
    if (seglen == 2 && seg[0] == '.' && seg[1] == '.') {
      while (o > 1 && out[o - 1] != '/')
        o--;
      if (o > 1)
        o--;
      else
        o = 1;
      continue;
    }

    if (o > 1) {
      if (o + 1 >= outlen)
        return -ENAMETOOLONG;
      out[o++] = '/';
    }
    if (o + seglen >= outlen)
      return -ENAMETOOLONG;
    for (size_t i = 0; i < seglen; i++)
      out[o++] = seg[i];
  }
  out[o] = '\0';
  return 0;
}

static struct {
  const vfs_ops_t *ops;
  vfs_iterate_fn fn;
} g_iter_tab[8];
static struct {
  const vfs_fs_ops_t *ops;
  vfs_lookup_ex_fn fn;
} g_lkex_tab[8];

void vfs_register_iterate(const vfs_ops_t *ops, vfs_iterate_fn fn) {
  for (int i = 0; i < 8; i++)
    if (!g_iter_tab[i].ops || g_iter_tab[i].ops == ops) {
      g_iter_tab[i].fn = fn;
      __atomic_store_n(&g_iter_tab[i].ops, ops, __ATOMIC_RELEASE);
      return;
    }
}
void vfs_register_lookup_ex(const vfs_fs_ops_t *ops, vfs_lookup_ex_fn fn) {
  for (int i = 0; i < 8; i++)
    if (!g_lkex_tab[i].ops || g_lkex_tab[i].ops == ops) {
      g_lkex_tab[i].ops = ops;
      g_lkex_tab[i].fn = fn;
      return;
    }
}
static vfs_iterate_fn iterate_of(const vfs_ops_t *ops) {
  for (int i = 0; ops && i < 8 && g_iter_tab[i].ops; i++)
    if (g_iter_tab[i].ops == ops)
      return g_iter_tab[i].fn;
  return NULL;
}
static vfs_lookup_ex_fn lookup_ex_of(const vfs_fs_ops_t *ops) {
  for (int i = 0; i < 8 && g_lkex_tab[i].ops; i++)
    if (g_lkex_tab[i].ops == ops)
      return g_lkex_tab[i].fn;
  return NULL;
}

vfs_node_t *vfs_node_new(void) {
  vfs_node_t *n = (vfs_node_t *)kmalloc_dirty(sizeof(*n));
  if (!n)
    return NULL;
  n->name[0] = '\0';
  memset(&n->flags, 0, offsetof(vfs_node_t, link_target) + 1 -
                           offsetof(vfs_node_t, flags));
  memset(&n->mtime_sec, 0, sizeof(*n) - offsetof(vfs_node_t, mtime_sec));
  return n;
}

// El mount mas especifico que cubre `norm` (con g_mounts_lock).
static struct vfs_mount *mount_best_in(struct vfs_mnt_ns *ns,
                                       const char *norm, size_t nlen) {
  struct vfs_mount *best = NULL;
  size_t bl = 0;
  for (struct vfs_mount *m = ns->mounts; m; m = m->next) {
    size_t ml = m->len;
    if (ml <= bl || ml > nlen)
      continue;
    // El ultimo caracter descarta casi todos sin comparar el resto.
    if (ml == 1 || ((norm[ml] == '\0' || norm[ml] == '/') &&
                    norm[ml - 1] == m->path[ml - 1] &&
                    memcmp(norm, m->path, ml) == 0)) {
      best = m;
      bl = ml;
    }
  }
  return best;
}

static struct vfs_mount *mount_best(const char *norm, size_t nlen) {
  return mount_best_in(cur_ns(), norm, nlen);
}

int vfs_resolve_path(const char *cwd, const char *in, char *out,
                     size_t outlen) {
  if (!in || !in[0] || !out || outlen < 2)
    return -EINVAL;

  if (in[0] == '/')
    return normalize_path(in, out, outlen);

  const char *base = (cwd && cwd[0]) ? cwd : "/";
  size_t blen = strlen(base);
  size_t ilen = strlen(in);
  char tmp[VFS_PATH_MAX * 2];
  if (blen + 1 + ilen >= sizeof(tmp))
    return -ENAMETOOLONG;
  for (size_t i = 0; i < blen; i++)
    tmp[i] = base[i];
  tmp[blen] = '/';
  for (size_t i = 0; i < ilen; i++)
    tmp[blen + 1 + i] = in[i];
  tmp[blen + 1 + ilen] = '\0';
  return normalize_path(tmp, out, outlen);
}

// ===========================================================================
// Mount / umount
// ===========================================================================
int vfs_mount(const char *path, vfs_fs_ops_t *ops, void *fs_priv) {
  if (!path || !ops)
    return -EINVAL;

  char norm[VFS_PATH_MAX];
  int rc = normalize_path(path, norm, sizeof(norm));
  if (rc != 0)
    return rc;

  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);

  // En la tabla inicial no se apilan montajes; en un espacio privado si (como Linux).
  if (cur_ns() == &g_init_ns)
    for (struct vfs_mount *m = NS_MOUNTS; m; m = m->next) {
      if (strcmp(m->path, norm) == 0) {
        spin_unlock_irqrestore(&g_mounts_lock, flags);
        return -EEXIST;
      }
    }

  struct vfs_mount *m = (struct vfs_mount *)kzalloc(sizeof(*m));
  if (!m) {
    spin_unlock_irqrestore(&g_mounts_lock, flags);
    return -ENOMEM;
  }
  m->private_fs = cur_ns() != &g_init_ns;

  size_t plen = strlen(norm);
  for (size_t i = 0; i < plen; i++)
    m->path[i] = norm[i];
  m->path[plen] = '\0';
  m->ops = ops;
  m->fs_priv = fs_priv;
  m->len = plen;
  m->lookup_ex = lookup_ex_of(ops);
  m->next = NS_MOUNTS;
  NS_MOUNTS = m;

  spin_unlock_irqrestore(&g_mounts_lock, flags);

  LOG_INFO("[VFS] mount '%s' -> %s", norm, ops->name ? ops->name : "?");
  return 0;
}

// Copia un mount (con g_mounts_lock). NULL sin memoria.
static struct vfs_mount *mount_dup(const struct vfs_mount *m) {
  struct vfs_mount *c = (struct vfs_mount *)kmalloc(sizeof(*c));
  if (c) {
    memcpy(c, m, sizeof(*c));
    if (c->pin)
      vfs_node_ref(c->pin);
  }
  return c;
}

// Sin g_mounts_lock: soltar el inodo puede liberarlo.
static void mount_free(struct vfs_mount *m) {
  if (m->pin)
    vfs_node_free(m->pin);
  kfree(m);
}

static void mount_set_path(struct vfs_mount *m, const char *path) {
  size_t l = strlen(path);
  if (l >= sizeof(m->path))
    l = sizeof(m->path) - 1;
  memmove(m->path, path, l);
  m->path[l] = '\0';
  m->len = l;
}

static int path_is_under(const char *p, const char *mp, size_t mlen) {
  if (mlen == 1) // "/" : todo cuelga de ahí
    return p[0] == '/';
  return strncmp(p, mp, mlen) == 0 && (p[mlen] == '\0' || p[mlen] == '/');
}

// Bind de `source_path` (directorio o fichero) sobre `mount_path`, con los
// montajes que cuelguen del origen (MS_REC).
int vfs_mount_bind(const char *mount_path, const char *source_path) {
  if (!mount_path || !source_path)
    return -EINVAL;

  char norm_mount[VFS_PATH_MAX];
  char norm_source[VFS_PATH_MAX];
  if (normalize_path(mount_path, norm_mount, sizeof(norm_mount)) != 0)
    return -EINVAL;
  if (normalize_path(source_path, norm_source, sizeof(norm_source)) != 0)
    return -EINVAL;

  int lerr;
  vfs_node_t *src = vfs_lookup_err(norm_source, 0, &lerr);
  if (!src)
    return lerr;
  int src_dir = (src->flags & VFS_DIRECTORY) != 0;
  // La ruta ya sin symlinks.
  memcpy(norm_source, src->name, strlen(src->name) + 1);
  vfs_node_t *pin = NULL;
  if (!src_dir && tmpfs_is_file_node(src))
    pin = src; // la referencia pasa al montaje
  else
    vfs_node_free(src);
  vfs_node_t *dst = vfs_lookup_err(norm_mount, 0, &lerr);
  if (dst) {
    int dst_dir = (dst->flags & VFS_DIRECTORY) != 0;
    memcpy(norm_mount, dst->name, strlen(dst->name) + 1);
    vfs_node_free(dst);
    if (src_dir != dst_dir) {
      if (pin)
        vfs_node_free(pin);
      return -ENOTDIR;
    }
  }

  size_t slen = strlen(norm_source);
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  if (cur_ns() == &g_init_ns)
    for (struct vfs_mount *m = NS_MOUNTS; m; m = m->next)
      if (strcmp(m->path, norm_mount) == 0) {
        spin_unlock_irqrestore(&g_mounts_lock, flags);
        if (pin)
          vfs_node_free(pin);
        return -EEXIST;
      }

  struct vfs_mount *base = mount_best(norm_source, slen);
  if (!base) {
    spin_unlock_irqrestore(&g_mounts_lock, flags);
    if (pin)
      vfs_node_free(pin);
    return -ENOENT;
  }
  // Primero el propio bind; despues los montajes que cuelgan del origen (por
  // delante en la lista: si apilan sobre la misma ruta, mandan ellos).
  struct vfs_mount *head = mount_dup(base);
  if (!head) {
    spin_unlock_irqrestore(&g_mounts_lock, flags);
    if (pin)
      vfs_node_free(pin);
    return -ENOMEM;
  }
  const char *rel = base->len == 1 ? norm_source : norm_source + base->len;
  if (!strcmp(rel, "/"))
    rel = "";
  if (strlen(base->root) + strlen(rel) >= sizeof(head->root)) {
    spin_unlock_irqrestore(&g_mounts_lock, flags);
    mount_free(head);
    if (pin)
      vfs_node_free(pin);
    return -ENAMETOOLONG;
  }
  memcpy(head->root + strlen(base->root), rel, strlen(rel) + 1);
  mount_set_path(head, norm_mount);
  memcpy(head->bind_source, norm_source, slen + 1);
  head->is_bind = 1;
  head->inherited = 0;
  if (head->pin) // el de `base`, que conserva su referencia
    vfs_node_free(head->pin);
  head->pin = pin;
  struct vfs_mount *chain = head, *tail = head;

  // Submontajes: se copian en el orden de la lista (el primero manda).
  struct vfs_mount *subs = NULL, **subp = &subs;
  size_t ml = strlen(norm_mount);
  for (struct vfs_mount *m = NS_MOUNTS; m; m = m->next) {
    if (m == base || m->len <= slen || !path_is_under(m->path, norm_source, slen))
      continue;
    const char *suffix = m->path + (slen == 1 ? 0 : slen);
    if (path_is_under(m->path, norm_mount, ml) || ml + strlen(suffix) >= sizeof(m->path))
      continue; // el destino esta dentro del origen: no recursar sobre si mismo
    struct vfs_mount *c = mount_dup(m);
    if (!c)
      break;
    char np[VFS_PATH_MAX];
    size_t pl = ml == 1 ? 0 : ml;
    memcpy(np, norm_mount, pl);
    memcpy(np + pl, suffix, strlen(suffix) + 1);
    mount_set_path(c, np);
    c->is_bind = 1;
    c->inherited = 0;
    c->next = NULL;
    *subp = c;
    subp = &c->next;
  }
  if (subs) {
    *subp = head;
    chain = subs;
  }
  tail->next = NS_MOUNTS;
  NS_MOUNTS = chain;
  spin_unlock_irqrestore(&g_mounts_lock, flags);

  LOG_INFO("[VFS] bind mount '%s' -> '%s'", norm_mount, norm_source);
  return 0;
}

// Un modulo .kur que se descarga no puede dejar mounts cuyas ops viven en sus
// paginas (p. ej. debugfs de LinuxKPI): tras el pivot_root el mount real puede
// haber quedado en /oldroot/... y el umount del test solo quita el bind, asi
// que /proc/mounts leia ops liberadas y el kernel entraba en panico. Se
// retiran esos mounts y los binds cuyo origen cuelga de ellos.
int vfs_drop_mounts_in_range(uint64_t base, uint64_t size) {
  int dropped = 0;
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  for (struct vfs_mnt_ns *ns = g_ns_list; ns; ns = ns->next) {
    struct vfs_mount **pp = &ns->mounts;
    while (*pp) {
      struct vfs_mount *m = *pp;
      if (m->ops && (uint64_t)(uintptr_t)m->ops >= base &&
          (uint64_t)(uintptr_t)m->ops < base + size) {
        LOG_WARN("[VFS] mount '%s' retirado: su sistema de ficheros se descargo", m->path);
        *pp = m->next;
        kfree(m);
        dropped++;
        continue;
      }
      pp = &m->next;
    }
  }
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  return dropped;
}

int vfs_umount(const char *path) {
  if (!path)
    return -EINVAL;

  char norm[VFS_PATH_MAX];
  int rc = normalize_path(path, norm, sizeof(norm));
  if (rc != 0)
    return rc;

  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);

  size_t nlen = strlen(norm);

  for (struct vfs_mount *m = NS_MOUNTS; m; m = m->next) {
    if (strcmp(m->path, norm) == 0)
      continue;
    if (norm[0] == '/' && nlen == 1) {
      if (m->path[0] == '/' && m->path[1] != '\0') {
        spin_unlock_irqrestore(&g_mounts_lock, flags);
        return -EBUSY;
      }
    } else if (strncmp(m->path, norm, nlen) == 0 && m->path[nlen] == '/') {
      spin_unlock_irqrestore(&g_mounts_lock, flags);
      return -EBUSY;
    }
  }

  struct vfs_mount **pp = &NS_MOUNTS;
  while (*pp) {
    if (strcmp((*pp)->path, norm) == 0) {
      struct vfs_mount *victim = *pp;
      *pp = victim->next;
      spin_unlock_irqrestore(&g_mounts_lock, flags);
      LOG_INFO("[VFS] umount '%s'", norm);
      mount_free(victim);
      return 0;
    }
    pp = &(*pp)->next;
  }

  spin_unlock_irqrestore(&g_mounts_lock, flags);
  return -ENOENT;
}

// ---------------------------------------------------------------------------
// [2.2] pivot_root.
//
// Reescribe la tabla de mounts: el mount exacto en new_root pasa a '/',
// los mounts bajo new_root pierden el prefijo, el antiguo '/' se mueve
// a put_old, y el resto de mounts se reubican bajo put_old + path.
//
// No toca inodos, fds, ni cwd del llamante: el árbol se reconstruye
// en cada vfs_lookup().
// ---------------------------------------------------------------------------
struct pivot_ctx {
  const char *nr, *po_rel;
  size_t nrlen;
  struct vfs_mnt_ns *ns;
  vfs_node_t *seen[512];
  int nseen;
};

// Ruta `p` del arbol viejo tras el pivot: pasa a colgar de put_old. po_rel ""
// = el arbol viejo desaparece (pivot_root(".",".")).
static void pivot_path_old(const struct pivot_ctx *c, char *p) {
  char out[VFS_PATH_MAX];
  size_t pl = strlen(c->po_rel), ml = strlen(p);
  if (!pl) {
    // Un /proc abierto en el sigue valiendo en Linux (bubblewrap escribe
    // uid_map por ese fd despues del pivot): procfs es uno solo, asi que pasa
    // al /proc de la raiz nueva.
    const char *proc = NULL;
    for (const char *q = p; *q && !proc; q++)
      if (strncmp(q, "/proc", 5) == 0 && (q[5] == '\0' || q[5] == '/'))
        proc = q;
    if (proc)
      memcpy(out, proc, strlen(proc) + 1);
    else
      memcpy(out, "/", 2);
  } else {
    if (ml == 1)
      ml = 0;
    if (pl + ml >= sizeof(out))
      return;
    memcpy(out, c->po_rel, pl);
    memcpy(out + pl, p, ml);
    out[pl + ml] = '\0';
  }
  memcpy(p, out, strlen(out) + 1);
}

// La ruta `p` tras el pivot: lo que esta bajo la raiz nueva sube a "/".
static void pivot_path(const struct pivot_ctx *c, char *p) {
  if (!path_is_under(p, c->nr, c->nrlen)) {
    pivot_path_old(c, p);
    return;
  }
  const char *suffix = p + c->nrlen;
  if (!*suffix)
    suffix = "/";
  memmove(p, suffix, strlen(suffix) + 1);
}

// cwd y ficheros abiertos de los procesos del espacio: en Linux apuntan a
// inodos; aqui llevan la ruta, que hay que reescribir.
static int pivot_proc_cb(process_t *p, void *arg) {
  struct pivot_ctx *c = (struct pivot_ctx *)arg;
  struct vfs_mnt_ns *ns = p->mntns ? (struct vfs_mnt_ns *)p->mntns : &g_init_ns;
  if (ns != c->ns)
    return 0;
  unsigned long ffl = process_fs_lock();
  if (p->fs->cwd[0] == '/')
    pivot_path(c, p->fs->cwd);
  process_fs_unlock(ffl);
  for (int i = 0; i < MAX_PROCESS_FDS; i++) {
    file_descriptor_t *f = p->fds[i];
    vfs_node_t *n = f ? f->node : NULL;
    if (!n || n->mntns != c->ns || n->name[0] != '/')
      continue;
    int k = 0;
    while (k < c->nseen && c->seen[k] != n)
      k++;
    if (k < c->nseen || c->nseen >= 512)
      continue;
    c->seen[c->nseen++] = n;
    pivot_path(c, n->name);
  }
  return 0;
}

// Los directorios abiertos antes de clone(CLONE_NEWNS) siguen siendo del
// espacio del padre y pivot_proc_cb no los toca. El que hace pivot_root se
// queda con una copia propia en este espacio para que tambien se reescriban:
// bubblewrap abre /proc antes del clone y lo usa despues del pivot.
static void pivot_own_dirfds(void) {
  process_t *p = process_current();
  if (!p)
    return;
  for (int i = 0; i < MAX_PROCESS_FDS; i++) {
    file_descriptor_t *f = p->fds[i];
    vfs_node_t *n = f ? f->node : NULL;
    if (!n || !(n->flags & VFS_DIRECTORY) || n->name[0] != '/' || !n->mntns ||
        n->mntns == cur_ns())
      continue;
    vfs_node_t *mine = vfs_lookup(n->name);
    if (!mine)
      continue;
    file_descriptor_t *nf = vfs_kernel_fd_new(mine, f->flags);
    vfs_node_free(mine);
    if (!nf)
      continue;
    mutex_lock(&p->fd_lock);
    int same = p->fds[i] == f;
    if (same)
      p->fds[i] = nf;
    mutex_unlock(&p->fd_lock);
    vfs_fd_put_ref(same ? f : nf);
  }
}

int vfs_pivot_root(const char *new_root, const char *put_old) {
  if (!new_root || !put_old)
    return -EINVAL;

  char nr[VFS_PATH_MAX];
  char po[VFS_PATH_MAX];
  int rc = normalize_path(new_root, nr, sizeof(nr));
  if (rc != 0)
    return rc;
  rc = normalize_path(put_old, po, sizeof(po));
  if (rc != 0)
    return rc;

  if (strcmp(nr, "/") == 0)
    return -EINVAL;

  size_t nrlen = strlen(nr);
  if (!path_is_under(po, nr, nrlen))
    return -EINVAL;
  // pivot_root(".", "."): el viejo raiz se descarta (solo en espacios privados).
  int discard = po[nrlen] == '\0';
  if (discard && cur_ns() == &g_init_ns)
    return -EINVAL;

  {
    unsigned long lf = spin_lock_irqsave(&g_mounts_lock);
    struct vfs_mount *found = NULL;
    for (struct vfs_mount *m = NS_MOUNTS; m; m = m->next) {
      if (strcmp(m->path, nr) == 0) {
        found = m;
        break;
      }
    }
    spin_unlock_irqrestore(&g_mounts_lock, lf);
    if (!found)
      return -EINVAL;
  }

  int lerr;
  vfs_node_t *po_node = vfs_lookup_err(po, 0, &lerr);
  if (!po_node)
    return lerr;
  if (!(po_node->flags & VFS_DIRECTORY)) {
    vfs_node_free(po_node);
    return -ENOTDIR;
  }
  vfs_node_free(po_node);

  struct pivot_ctx *c = (struct pivot_ctx *)kzalloc(sizeof(*c));
  if (!c)
    return -ENOMEM;
  c->nr = nr;
  c->nrlen = nrlen;
  c->po_rel = po + nrlen;
  c->ns = cur_ns();
  pivot_own_dirfds();

  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  struct vfs_mount **pp = &NS_MOUNTS;
  // La lista va del mas nuevo al mas viejo. La raiz nueva es el primer montaje
  // en `nr`; lo mas viejo en `nr` o por debajo queda tapado por ella y es del
  // arbol viejo (bubblewrap monta su raiz encima de /tmp).
  int below_new_root = 0;
  struct vfs_mount *dead = NULL;
  while (*pp) {
    struct vfs_mount *m = *pp;
    int in_new = !below_new_root && path_is_under(m->path, nr, nrlen);
    if (!below_new_root && strcmp(m->path, nr) == 0)
      below_new_root = 1;
    if (discard && !in_new) {
      *pp = m->next;
      m->next = dead;
      dead = m;
      continue;
    }
    if (in_new)
      pivot_path(c, m->path);
    else
      pivot_path_old(c, m->path);
    m->len = strlen(m->path);
    pp = &m->next;
  }
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  while (dead) {
    struct vfs_mount *m = dead;
    dead = m->next;
    mount_free(m);
  }

  process_for_each(pivot_proc_cb, c);
  kfree(c);
  LOG_INFO("[VFS] pivot_root('%s', '%s') OK", nr, po);
  return 0;
}

// ---------------------------------------------------------------------------
// Espacios de montaje
// ---------------------------------------------------------------------------
// Libera una lista de mounts ya fuera de toda tabla; los FS privados que se
// quedan sin mounts se destruyen.
static void mounts_release(struct vfs_mount *list) {
  while (list) {
    struct vfs_mount *m = list;
    list = m->next;
    if (m->pin) { // antes de destruir el FS
      vfs_node_free(m->pin);
      m->pin = NULL;
    }
    if (m->private_fs && m->ops && m->ops->umount) {
      unsigned long f = spin_lock_irqsave(&g_mounts_lock);
      int used = fs_referenced(m->ops, m->fs_priv);
      for (struct vfs_mount *o = list; o && !used; o = o->next)
        used = o->ops == m->ops && o->fs_priv == m->fs_priv;
      spin_unlock_irqrestore(&g_mounts_lock, f);
      if (!used)
        m->ops->umount(m->fs_priv);
    }
    kfree(m);
  }
}

// Copia la tabla del proceso actual. `owner` = user_ns del que la crea.
void *vfs_mntns_clone(void *owner) {
  struct vfs_mnt_ns *ns = (struct vfs_mnt_ns *)kzalloc(sizeof(*ns));
  if (!ns)
    return NULL;
  ns->refs = 1;
  ns->owner = owner;
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  struct vfs_mount **tail = &ns->mounts;
  for (struct vfs_mount *m = NS_MOUNTS; m; m = m->next) {
    struct vfs_mount *c = mount_dup(m);
    if (!c) {
      spin_unlock_irqrestore(&g_mounts_lock, flags);
      mounts_release(ns->mounts);
      kfree(ns);
      return NULL;
    }
    c->inherited = 1;
    if (owner)
      c->locked = (uint32_t)c->mflags &
                  (VFS_MS_RDONLY | VFS_MS_NOSUID | VFS_MS_NODEV | VFS_MS_NOEXEC);
    c->next = NULL;
    *tail = c;
    tail = &c->next;
  }
  ns->next = g_ns_list;
  g_ns_list = ns;
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  return ns;
}

void *vfs_mntns_get(void *p) {
  struct vfs_mnt_ns *ns = (struct vfs_mnt_ns *)p;
  if (ns)
    __atomic_add_fetch(&ns->refs, 1, __ATOMIC_ACQ_REL);
  return ns;
}

void vfs_mntns_put(void *p) {
  struct vfs_mnt_ns *ns = (struct vfs_mnt_ns *)p;
  if (!ns || __atomic_sub_fetch(&ns->refs, 1, __ATOMIC_ACQ_REL) > 0)
    return;
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  struct vfs_mnt_ns **pp = &g_ns_list;
  while (*pp && *pp != ns)
    pp = &(*pp)->next;
  if (*pp)
    *pp = ns->next;
  struct vfs_mount *list = ns->mounts;
  ns->mounts = NULL;
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  mounts_release(list);
  kfree(ns);
}

void *vfs_mntns_owner(void *p) {
  return p ? ((struct vfs_mnt_ns *)p)->owner : NULL;
}

// MNT_DETACH: quita `path` y todo lo que cuelgue.
int vfs_umount_detach(const char *path) {
  char norm[VFS_PATH_MAX];
  int rc = normalize_path(path, norm, sizeof(norm));
  if (rc != 0)
    return rc;
  size_t nlen = strlen(norm);
  struct vfs_mount *gone = NULL;
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  struct vfs_mount **pp = &NS_MOUNTS;
  int top_done = 0;
  while (*pp) {
    struct vfs_mount *m = *pp;
    int exact = strcmp(m->path, norm) == 0;
    if ((exact && !top_done) || (m->len > nlen && path_is_under(m->path, norm, nlen))) {
      top_done |= exact;
      *pp = m->next;
      m->next = gone;
      gone = m;
      continue;
    }
    pp = &m->next;
  }
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  if (!top_done) {
    mounts_release(gone);
    return -EINVAL;
  }
  mounts_release(gone);
  return 0;
}

void vfs_set_mount_private(const char *path) {
  char norm[VFS_PATH_MAX];
  if (normalize_path(path, norm, sizeof(norm)) != 0)
    return;
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  for (struct vfs_mount *m = NS_MOUNTS; m; m = m->next)
    if (strcmp(m->path, norm) == 0) {
      m->private_fs = 1;
      break;
    }
  spin_unlock_irqrestore(&g_mounts_lock, flags);
}

// Flags del mount de `path`: lo que un userns no puede quitar y si es heredado.
int vfs_mount_info(const char *path, uint32_t *locked, int *inherited, int *is_bind) {
  char norm[VFS_PATH_MAX];
  if (normalize_path(path, norm, sizeof(norm)) != 0)
    return -EINVAL;
  int rc = -EINVAL;
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  for (struct vfs_mount *m = NS_MOUNTS; m; m = m->next)
    if (strcmp(m->path, norm) == 0) {
      if (locked)
        *locked = m->locked;
      if (inherited)
        *inherited = m->inherited;
      if (is_bind)
        *is_bind = m->is_bind;
      rc = 0;
      break;
    }
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  return rc;
}

// proc/sysfs/devfs para un espacio privado: el mismo FS que ve el sistema en
// `from` (subdirectorio `sub`) montado en `target`.
int vfs_mount_system(const char *target, const char *from, const char *sub) {
  char norm[VFS_PATH_MAX];
  if (normalize_path(target, norm, sizeof(norm)) != 0)
    return -EINVAL;
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  struct vfs_mount *src = NULL;
  for (struct vfs_mount *m = g_init_ns.mounts; m && !src; m = m->next)
    if (strcmp(m->path, from) == 0)
      src = m;
  struct vfs_mount *c = src ? mount_dup(src) : NULL;
  if (!c) {
    spin_unlock_irqrestore(&g_mounts_lock, flags);
    return src ? -ENOMEM : -ENODEV;
  }
  if (strlen(c->root) + strlen(sub) < sizeof(c->root))
    memcpy(c->root + strlen(c->root), sub, strlen(sub) + 1);
  mount_set_path(c, norm);
  c->inherited = 0;
  c->locked = 0;
  c->private_fs = 0;
  c->next = NS_MOUNTS;
  NS_MOUNTS = c;
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  return 0;
}

// Identidad de una ruta (FS + ruta dentro del FS), para los sockets AF_UNIX:
// dos rutas que llegan al mismo fichero por un bind dan la misma cadena.
int vfs_canon_path(const char *path, char *out, size_t outlen) {
  // Siguiendo el enlace final, como connect() de Linux: flatpak deja en
  // $XDG_RUNTIME_DIR/wayland-0 un enlace a /run/flatpak/wayland-0.
  vfs_node_t *n = vfs_lookup(path);
  if (!n)
    return -ENOENT;
  char norm[VFS_PATH_MAX];
  memcpy(norm, n->name, strlen(n->name) + 1);
  vfs_node_free(n);
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  struct vfs_mount *m = mount_best(norm, strlen(norm));
  if (!m) {
    spin_unlock_irqrestore(&g_mounts_lock, flags);
    return -ENOENT;
  }
  const char *rel = m->len == 1 ? norm : norm + m->len;
  int w = snprintf(out, outlen, "/%lx%s%s", (unsigned long)(uintptr_t)m->fs_priv,
                   m->root, rel);
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  return (w > 0 && (size_t)w < outlen) ? 0 : -ENAMETOOLONG;
}

struct vfs_fs_ops *vfs_get_mount_ops(const char *path) {
  if (!path)
    return NULL;
  char norm[VFS_PATH_MAX];
  if (normalize_path(path, norm, sizeof(norm)) != 0)
    return NULL;

  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  struct vfs_mount *best = NULL;
  size_t best_len = 0;
  size_t norm_len = strlen(norm);
  for (struct vfs_mount *m = NS_MOUNTS; m; m = m->next) {
    size_t ml = strlen(m->path);
    if (ml > best_len) {
      int match = 0;
      if (ml == 1 && m->path[0] == '/')
        match = 1;
      else if (ml <= norm_len && strncmp(norm, m->path, ml) == 0) {
        if (norm[ml] == '\0' || norm[ml] == '/')
          match = 1;
      }
      if (match) {
        best = m;
        best_len = ml;
      }
    }
  }
  struct vfs_fs_ops *ret = best ? best->ops : NULL;
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  return ret;
}

void *vfs_get_mount_priv(const char *path) {
  if (!path)
    return NULL;
  char norm[VFS_PATH_MAX];
  if (normalize_path(path, norm, sizeof(norm)) != 0)
    return NULL;

  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  void *ret = NULL;
  for (struct vfs_mount *m = NS_MOUNTS; m; m = m->next) {
    if (strcmp(m->path, norm) == 0) {
      ret = m->fs_priv;
      break;
    }
  }
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  return ret;
}


// ---------------------------------------------------------------------------
// [ext2 E0.1] Banderas de montaje, umount con comprobación de uso, sync global.
// ---------------------------------------------------------------------------
unsigned long vfs_mount_flags(const char *path) {
  if (!path)
    return 0;
  char norm[VFS_PATH_MAX];
  if (normalize_path(path, norm, sizeof(norm)) != 0)
    return 0;
  size_t nlen = strlen(norm);
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  struct vfs_mount *m = mount_best(norm, nlen);
  unsigned long ret = m ? m->mflags : 0;
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  return ret;
}

int vfs_set_mount_flags(const char *path, unsigned long mflags) {
  if (!path)
    return -EINVAL;
  char norm[VFS_PATH_MAX];
  int rc = normalize_path(path, norm, sizeof(norm));
  if (rc != 0)
    return rc;
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  rc = -EINVAL;
  for (struct vfs_mount *m = NS_MOUNTS; m; m = m->next)
    if (strcmp(m->path, norm) == 0) {
      m->mflags = mflags;
      rc = 0;
      break;
    }
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  return rc;
}

int vfs_sync_all(void) {
  struct {
    vfs_fs_ops_t *ops;
    void *priv;
  } snap[32];
  int n = 0;
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  for (struct vfs_mnt_ns *ns = g_ns_list; ns; ns = ns->next)
    for (struct vfs_mount *m = ns->mounts; m && n < 32; m = m->next)
      if (m->ops && m->ops->sync) {
        int dup = 0;
        for (int i = 0; i < n && !dup; i++)
          dup = snap[i].ops == m->ops && snap[i].priv == m->fs_priv;
        if (dup)
          continue;
        snap[n].ops = m->ops;
        snap[n].priv = m->fs_priv;
        n++;
      }
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  int worst = 0;
  for (int i = 0; i < n; i++) {
    int rc = snap[i].ops->sync(snap[i].priv);
    if (rc != 0)
      worst = rc;
  }
  return worst;
}

struct umount_busy_arg {
  const char *path;
  size_t len;
  int busy;
};

static int umount_busy_cb(process_t *p, void *argp) {
  struct umount_busy_arg *a = (struct umount_busy_arg *)argp;
  struct vfs_mnt_ns *ns = p->mntns ? (struct vfs_mnt_ns *)p->mntns : &g_init_ns;
  if (ns != cur_ns())
    return 0;
  char ucwd[VFS_PATH_MAX];
  process_fs_snapshot(p, ucwd, sizeof(ucwd), NULL, 0);
  if (path_is_under(ucwd, a->path, a->len)) {
    a->busy = 1;
    return 1;
  }
  for (int i = 0; i < MAX_PROCESS_FDS; i++) {
    file_descriptor_t *f = p->fds[i];
    if (f && f->node && path_is_under(f->node->name, a->path, a->len)) {
      a->busy = 1;
      return 1;
    }
  }
  return 0;
}

// Operaciones en curso (lookup, statfs) sobre el fs_priv de un mount: se
// cuentan dentro de g_mounts_lock, al elegir el mount. vfs_umount_fs espera a
// que lleguen a 0 antes de liberar el FS. Sin esto, el hilo que escribe
// /data/aurora.log buscaba en el ext2 de /data mientras init lo desmontaba y
// remontaba al arrancar: ext2_read_inode con el fs ya liberado (division por
// cero, panico en QEMU arrancando desde USB).
static int g_fs_ops_inflight;

static void fs_op_done(void) {
  __atomic_fetch_sub(&g_fs_ops_inflight, 1, __ATOMIC_RELEASE);
}

static void fs_ops_drain(void) {
  for (int i = 0; i < 5000 && __atomic_load_n(&g_fs_ops_inflight, __ATOMIC_ACQUIRE) > 0; i++)
    sched_yield();
}

int vfs_umount_fs(const char *path) {
  if (!path)
    return -EINVAL;
  char norm[VFS_PATH_MAX];
  int rc = normalize_path(path, norm, sizeof(norm));
  if (rc != 0)
    return rc;
  if (strcmp(norm, "/") == 0)
    return -EBUSY;

  vfs_fs_ops_t *ops = NULL;
  void *priv = NULL;
  int found = 0;
  unsigned long fl = spin_lock_irqsave(&g_mounts_lock);
  for (struct vfs_mount *m = NS_MOUNTS; m; m = m->next)
    if (strcmp(m->path, norm) == 0) {
      ops = m->ops;
      priv = m->fs_priv;
      found = 1;
      break;
    }
  spin_unlock_irqrestore(&g_mounts_lock, fl);
  if (!found)
    return -ENOENT;

  struct umount_busy_arg ba = {.path = norm, .len = strlen(norm), .busy = 0};
  process_for_each(umount_busy_cb, &ba);
  if (ba.busy)
    return -EBUSY;

  klog_file_quiesce(norm); // el hilo del log en vivo suelta su inodo antes de liberar el FS
  if (ops && ops->sync)
    ops->sync(priv);
  rc = vfs_umount(norm); // -EBUSY si hay mounts anidados
  if (rc != 0) {
    klog_file_resume();
    return rc;
  }
  fs_ops_drain(); // ya no esta en la tabla: nadie nuevo llega a priv
  // Si otro bind u otro espacio lo sigue usando, se libera con el ultimo.
  fl = spin_lock_irqsave(&g_mounts_lock);
  int used = fs_referenced(ops, priv);
  if (used)
    for (struct vfs_mnt_ns *ns = g_ns_list; ns; ns = ns->next)
      for (struct vfs_mount *m = ns->mounts; m; m = m->next)
        if (m->ops == ops && m->fs_priv == priv)
          m->private_fs = 1;
  spin_unlock_irqrestore(&g_mounts_lock, fl);
  if (!used && ops && ops->umount)
    ops->umount(priv);
  klog_file_resume();
  return 0;
}

// ===========================================================================
// Lookup
// ===========================================================================

// Resuelve el target de un symlink a un path absoluto normalizado.
//   - `symlink_path`: path normalizado del propio symlink.
//   - `target`: contenido del symlink (absoluto o relativo).
static int resolve_symlink_target(const char *symlink_path, const char *target,
                                  char *out, size_t outlen) {
  if (!target || !target[0])
    return -EINVAL;

  if (target[0] == '/')
    return normalize_path(target, out, outlen);

  char dir[VFS_PATH_MAX];
  const char *last_slash = NULL;
  for (const char *p = symlink_path; *p; p++)
    if (*p == '/')
      last_slash = p;
  if (!last_slash) {
    dir[0] = '/';
    dir[1] = '\0';
  } else {
    size_t dlen = (size_t)(last_slash - symlink_path);
    if (dlen == 0)
      dlen = 1;
    if (dlen >= sizeof(dir))
      return -ENAMETOOLONG;
    memcpy(dir, symlink_path, dlen);
    dir[dlen] = '\0';
  }

  char tmp[VFS_PATH_MAX * 2];
  size_t dl = strlen(dir);
  size_t tl = strlen(target);
  if (dl + 1 + tl + 1 > sizeof(tmp))
    return -ENAMETOOLONG;
  memcpy(tmp, dir, dl);
  tmp[dl] = '/';
  memcpy(tmp + dl + 1, target, tl + 1);
  return normalize_path(tmp, out, outlen);
}

// Perfil (/proc/aurora-prof): lookups por FS (0 tarfs, 1 tmpfs, 2 ext2,
// 3 otros; +4 los que no encuentran nada) y 8 = vfs_lookup completo. Por CPU:
// un contador comun rebotaba entre las CPUs en cada stat.
static struct {
  uint64_t cyc[9], cnt[9];
} __attribute__((aligned(64))) g_prof_lk[MAX_CPUS];
static inline void prof_lk(int k, uint64_t t0) {
  uint32_t c = smp_processor_id();
  g_prof_lk[c].cyc[k] += __builtin_ia32_rdtsc() - t0;
  g_prof_lk[c].cnt[k]++;
}
uint64_t prof_lk_read(int k, uint64_t *cyc) {
  uint64_t n = 0;
  *cyc = 0;
  for (int c = 0; c < MAX_CPUS; c++) {
    n += g_prof_lk[c].cnt[k];
    *cyc += g_prof_lk[c].cyc[k];
  }
  return n;
}

static vfs_node_t *vfs_lookup_x(struct vfs_mnt_ns *ns, const char *path,
                                int no_follow, int expand, int *err,
                                char *last);

// Symlinks en componentes INTERMEDIOS (sysfs: /sys/class/input/event0/dev, con
// event0 -> ../../devices/...). Solo se intenta cuando el lookup directo falla,
// asi el coste no recae en las rutas normales. Si algun prefijo es un symlink,
// escribe en `out` la ruta con ese prefijo sustituido por su destino.
static int expand_mid_symlink(struct vfs_mnt_ns *ns, const char *norm,
                              char *out, size_t outlen) {
  size_t len = strlen(norm);
  char prefix[VFS_PATH_MAX];
  // Atajo: si el directorio padre se resuelve directamente y no es un
  // symlink, ningun componente intermedio lo es: el ultimo simplemente no
  // existe (lo normal en las sondas ENOENT de Wine/glibc). Antes se
  // buscaba cada prefijo, y cada prefijo que fallaba repetia lo mismo.
  size_t last = len;
  while (last > 0 && norm[last] != '/')
    last--;
  if (last > 0 && last < sizeof(prefix)) {
    memcpy(prefix, norm, last);
    prefix[last] = 0;
    vfs_node_t *pn = vfs_lookup_x(ns, prefix, 1, 0, NULL, NULL);
    if (pn) {
      int sym = pn->is_symlink;
      vfs_node_free(pn);
      if (!sym)
        return 0;
    }
  }
  for (size_t i = 1; i < len; i++) {
    if (norm[i] != '/')
      continue;
    memcpy(prefix, norm, i);
    prefix[i] = 0;
    // Sin expandir: los prefijos anteriores ya se comprobaron en orden, asi
    // que si este falla es que de verdad no existe.
    vfs_node_t *n = vfs_lookup_x(ns, prefix, 1, 0, NULL, NULL);
    if (!n)
      return 0;
    if (n->is_symlink) {
      char target[VFS_PATH_MAX];
      int rc = resolve_symlink_target(prefix, n->link_target, target,
                                      sizeof(target));
      vfs_node_free(n);
      if (rc != 0)
        return 0;
      size_t tl = strlen(target), rl = len - i;
      if (tl + rl + 1 > outlen)
        return 0;
      memcpy(out, target, tl);
      memcpy(out + tl, norm + i, rl + 1);
      return 1;
    }
    vfs_node_free(n);
  }
  return 0;
}

// Sustituye en `norm` el symlink norm[0..plen) por su destino `target`,
// conservando lo que venga detras.
static int splice_link(char *norm, size_t plen, const char *target) {
  char tmp[VFS_PATH_MAX * 3];
  size_t o = 0, tl = strlen(target), rl = strlen(norm + plen);
  if (!tl)
    return -EINVAL;
  if (target[0] != '/') {
    o = plen;
    while (o > 0 && norm[o - 1] != '/')
      o--;
    memcpy(tmp, norm, o); // directorio del enlace, con su '/'
  }
  if (o + tl + rl + 1 > sizeof(tmp))
    return -ENAMETOOLONG;
  memcpy(tmp + o, target, tl);
  memcpy(tmp + o + tl, norm + plen, rl + 1);
  return normalize_path(tmp, norm, VFS_PATH_MAX);
}

// Busca `path`: elige el mount, delega en su FS y sigue los symlinks (los
// intermedios siempre; el ultimo, salvo no_follow). Los bind se traducen dentro
// de la tabla de mounts. expand = 0: no buscar symlinks intermedios.
// Pone en el nodo la ruta que ve el usuario (magic + norm).
static int name_node(vfs_node_t *node, const char *magic, size_t mglen,
                     const char *norm, size_t nlen) {
  if (mglen && nlen == 1)
    nlen = 0; // la raiz del otro: queda "/proc/<pid>/root"
  if (mglen + nlen + 1 > sizeof(node->name))
    return 0;
  memcpy(node->name, magic, mglen);
  memcpy(node->name + mglen, norm, nlen);
  node->name[mglen + nlen] = '\0';
  return 1;
}

// ns = espacio de montaje en el que se busca. Con /proc/<pid>/root/... cambia
// al del otro proceso; el nodo conserva la ruta con la que se pidio.
#define VFS_MAX_LINKS 40
static vfs_node_t *vfs_lookup_walk(struct vfs_mnt_ns *ns, const char *path,
                                   int no_follow, int expand, int *err,
                                   char *last, void **held_ns) {
  int dummy;
  if (!err)
    err = &dummy;
  *err = -ENOENT;
  if (!path)
    return NULL;
  char norm[VFS_PATH_MAX]; // ruta que ve el usuario
  char inner[VFS_PATH_MAX]; // la misma dentro del origen de un bind
  char link[VFS_PATH_MAX];
  if ((*err = normalize_path(path, norm, sizeof(norm))) != 0)
    return NULL;
  *err = -ENOENT;
  char magic[64]; // "/proc/<pid>/root" ya atravesado
  size_t mglen = 0;
  uint32_t foreign = 0; // VFS_MS_* que impone haber pasado al espacio de otro
  magic[0] = '\0';

  for (int depth = 0; depth < VFS_MAX_LINKS; depth++) {
    char *cur = norm;
    size_t nlen = strlen(norm), clen = nlen;
    uint32_t mflags = 0;
    unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
    struct vfs_mount *m = mount_best_in(ns, cur, clen);
    if (m)
      mflags = (uint32_t)m->mflags | foreign;
    if (!m) {
      spin_unlock_irqrestore(&g_mounts_lock, flags);
      return NULL;
    }
    vfs_fs_ops_t *ops = m->ops;
    void *fs_priv = m->fs_priv;
    vfs_lookup_ex_fn ex = m->lookup_ex;
    if (m->pin && clen == m->len) { // bind de un fichero: el inodo sujeto
      vfs_node_t *held = m->pin;
      vfs_node_ref(held);
      spin_unlock_irqrestore(&g_mounts_lock, flags);
      vfs_node_t *node = tmpfs_rewrap(held);
      vfs_node_free(held);
      if (!node) {
        *err = -ENOMEM;
        return NULL;
      }
      if (!name_node(node, magic, mglen, norm, nlen)) {
        vfs_node_free(node);
        *err = -ENAMETOOLONG;
        return NULL;
      }
      if (!node->fs)
        node->fs = ops;
      node->mflags = mflags;
      node->mntns = cur_ns();
      return node;
    }
    const char *rel = m->len == 1 ? cur : cur + m->len;
    size_t rootlen = strlen(m->root);
    if (rootlen) {
      size_t rl = strlen(rel);
      if (rootlen + rl >= sizeof(inner)) {
        spin_unlock_irqrestore(&g_mounts_lock, flags);
        *err = -ENAMETOOLONG;
        return NULL;
      }
      memcpy(inner, m->root, rootlen);
      memcpy(inner + rootlen, rel, rl + 1);
      if (rl == 1 && rel[0] == '/')
        inner[rootlen] = '\0';
      rel = inner;
    }
    if (!*rel)
      rel = "/";
    // Enlace magico /proc/<pid>/root: se sigue si queda ruta detras o si el
    // llamante no pidio quedarse en el enlace. Un solo salto por busqueda.
    if (!mglen && ops == procfs_get_vfs_ops()) {
      char jail[VFS_PATH_MAX];
      void *other = NULL;
      size_t plen = 0;
      spin_unlock_irqrestore(&g_mounts_lock, flags);
      if (procfs_task_root(rel, &other, jail, sizeof(jail), &plen)) {
        const char *rest = rel + plen;
        size_t head = nlen - strlen(rest);
        if ((*rest || !no_follow) && head < sizeof(magic)) {
          size_t jl = strlen(jail), tl = strlen(rest);
          if (jl + tl + 2 > sizeof(link)) {
            vfs_mntns_put(other);
            *err = -ENAMETOOLONG;
            return NULL;
          }
          memcpy(magic, norm, head);
          magic[head] = '\0';
          mglen = head;
          memcpy(link, jail, jl);
          memcpy(link + jl, rest, tl + 1);
          if (!link[0]) {
            link[0] = '/';
            link[1] = '\0';
          }
          memcpy(norm, link, strlen(link) + 1);
          *held_ns = other;
          ns = other ? (struct vfs_mnt_ns *)other : &g_init_ns;
          // Como mnt_may_suid y SB_I_NODEV de Linux: lo montado por un espacio de
          // usuario ajeno (un FUSE propio puede decir "root, 4755") no da
          // privilegios ni dispositivos a quien lo mira desde fuera.
          void *owner = vfs_mntns_owner(other);
          process_t *me = process_current();
          if (owner && (!me || me->userns != owner))
            foreign = VFS_MS_NOSUID | VFS_MS_NODEV;
          *err = -ENOENT;
          continue;
        }
        vfs_mntns_put(other);
      }
      flags = spin_lock_irqsave(&g_mounts_lock);
      // La tabla pudo cambiar mientras estaba suelto el cerrojo.
      m = mount_best_in(ns, cur, clen);
      if (!m || m->ops != ops) {
        spin_unlock_irqrestore(&g_mounts_lock, flags);
        continue;
      }
      fs_priv = m->fs_priv;
      ex = m->lookup_ex;
    }
    __atomic_fetch_add(&g_fs_ops_inflight, 1, __ATOMIC_ACQ_REL);
    // FUSE puede tardar lo que quiera el demonio: con su propia referencia no
    // retiene los umount de los demas ni toca memoria liberada.
    int pinned = ops == fuse_get_vfs_ops();
    if (pinned) {
      fuse_pin(fs_priv);
      fs_op_done();
    }
    spin_unlock_irqrestore(&g_mounts_lock, flags);

    vfs_node_t *node = NULL;
    size_t lpos = 0;
    if (ex || ops->lookup) {
      uint64_t t0 = __builtin_ia32_rdtsc();
      node = ex ? ex(fs_priv, rel, link, &lpos) : ops->lookup(fs_priv, rel);
      if (pinned)
        fuse_unpin(fs_priv);
      else
        fs_op_done();
      int k = 3;
      if (ops->name) {
        if (ops->name[0] == 't' && ops->name[1] == 'a')
          k = 0; // tarfs
        else if (ops->name[0] == 't' && ops->name[1] == 'm')
          k = 1; // tmpfs
        else if (ops->name[0] == 'e')
          k = 2; // ext2
      }
      prof_lk(node ? k : k + 4, t0);
    } else if (!pinned) {
      fs_op_done();
    }

    if (node) {
      // El nodo lleva la ruta que ve el usuario, no la del origen del bind:
      // devfs, sysfs y procfs sacan de ella el directorio que listan, y los
      // openat relativos parten de ella.
      if (!name_node(node, magic, mglen, norm, nlen)) {
        vfs_node_free(node);
        *err = -ENAMETOOLONG;
        return NULL;
      }
      if (!node->fs)
        node->fs = ops;
      node->mflags = mflags;
      node->mntns = cur_ns();
      node->ref_count = 1; // la del llamante
      if (!node->is_symlink || no_follow)
        return node;
      memcpy(link, node->link_target, strlen(node->link_target) + 1);
      vfs_node_free(node);
      if ((*err = splice_link(norm, nlen, link)) != 0)
        return NULL;
      *err = -ENOENT;
      continue;
    }

    if (lpos > (size_t)-4096) {
      *err = -(int)((size_t)0 - lpos);
      return NULL;
    }
    if (lpos) { // symlink a mitad de ruta (lpos cuenta desde la raiz del FS)
      size_t rest = strlen(rel + lpos);
      if (!expand || rest >= nlen)
        return NULL;
      if ((*err = splice_link(norm, nlen - rest, link)) != 0)
        return NULL;
      *err = -ENOENT;
      continue;
    }
    if (!ex && expand && nlen > 1 && expand_mid_symlink(ns, norm, link, sizeof(link))) {
      if (normalize_path(link, norm, sizeof(norm)) != 0)
        return NULL;
      continue;
    }
    if (nlen == 1) {
      vfs_node_t *root = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
      if (!root)
        return NULL;
      if (!name_node(root, magic, mglen, norm, 1))
        root->name[0] = '/';
      root->flags = VFS_DIRECTORY;
      root->ref_count = 1;
      return root;
    }
    if (last)
      memcpy(last, norm, nlen + 1);
    return NULL;
  }
  *err = -ELOOP;
  return NULL;
}

static vfs_node_t *vfs_lookup_x(struct vfs_mnt_ns *ns, const char *path,
                                int no_follow, int expand, int *err,
                                char *last) {
  void *held = NULL;
  vfs_node_t *n =
      vfs_lookup_walk(ns, path, no_follow, expand, err, last, &held);
  vfs_mntns_put(held);
  return n;
}

vfs_node_t *vfs_lookup_err(const char *path, int no_follow, int *err) {
  uint64_t t0 = __builtin_ia32_rdtsc();
  vfs_node_t *n = vfs_lookup_x(cur_ns(), path, no_follow, 1, err, NULL);
  prof_lk(8, t0);
  return n;
}
vfs_node_t *vfs_lookup(const char *path) { return vfs_lookup_err(path, 0, NULL); }
vfs_node_t *vfs_lookup_nofollow(const char *path) {
  return vfs_lookup_err(path, 1, NULL);
}
int vfs_resolve_links(const char *path, char *out) {
  int err = 0;
  out[0] = '\0';
  vfs_node_t *n = vfs_lookup_x(cur_ns(), path, 0, 1, &err, out);
  if (n) {
    vfs_node_free(n);
    return -EEXIST;
  }
  return out[0] ? 0 : err;
}

// ===========================================================================
// Split de path normalizado en (dirname, basename).
// ===========================================================================
static int split_dirname(const char *path, char *dir_out, size_t dir_outlen,
                         char *base_out, size_t base_outlen) {
  if (!path || path[0] != '/' || !dir_out || !base_out)
    return -EINVAL;

  const char *last = NULL;
  for (const char *p = path; *p; p++) {
    if (*p == '/')
      last = p;
  }
  if (!last)
    return -EINVAL;

  const char *base_start = last + 1;
  if (*base_start == '\0')
    return -EINVAL;

  size_t blen = strlen(base_start);
  if (blen + 1 > base_outlen)
    return -ENAMETOOLONG;
  for (size_t i = 0; i < blen; i++)
    base_out[i] = base_start[i];
  base_out[blen] = '\0';

  size_t dlen = (size_t)(last - path);
  if (dlen == 0)
    dlen = 1;
  if (dlen + 1 > dir_outlen)
    return -ENAMETOOLONG;
  for (size_t i = 0; i < dlen; i++)
    dir_out[i] = path[i];
  dir_out[dlen] = '\0';

  return 0;
}

static vfs_node_t *resolve_parent(const char *path, char *base_out,
                                  size_t base_outlen, int *rc_out) {
  char norm[VFS_PATH_MAX];
  int rc = normalize_path(path, norm, sizeof(norm));
  if (rc != 0) {
    *rc_out = rc;
    return NULL;
  }

  if (strcmp(norm, "/") == 0) {
    *rc_out = -EINVAL;
    return NULL;
  }

  char dir_path[VFS_PATH_MAX];
  rc = split_dirname(norm, dir_path, sizeof(dir_path), base_out, base_outlen);
  if (rc != 0) {
    *rc_out = rc;
    return NULL;
  }

  vfs_node_t *parent = vfs_lookup_err(dir_path, 0, rc_out);
  if (!parent)
    return NULL;
  if (!(parent->flags & VFS_DIRECTORY)) {
    vfs_node_free(parent);
    *rc_out = -ENOTDIR;
    return NULL;
  }
  // Mounts con VFS_MS_RDONLY: ninguna modificación del espacio de nombres.
  if (parent->mflags & VFS_MS_RDONLY) {
    vfs_node_free(parent);
    *rc_out = -EROFS;
    return NULL;
  }
  *rc_out = 0;
  return parent;
}

// ===========================================================================
// Operaciones de namespace
// ===========================================================================
int vfs_create(const char *path, uint32_t mode) {
  if (!path)
    return -EINVAL;

  char base[VFS_PATH_MAX];
  int rc;
  vfs_node_t *parent = resolve_parent(path, base, sizeof(base), &rc);
  if (!parent)
    return rc;

  // [3.4.d] Requerir W+X en el directorio padre.
  int acc = vfs_check_access(parent, VFS_W_OK | VFS_X_OK);
  if (acc != 0) {
    vfs_node_free(parent);
    return acc;
  }

  if (!parent->ops || !parent->ops->create) {
    vfs_node_free(parent);
    return -EROFS;
  }
  rc = parent->ops->create(parent, base, mode & 07777);
  vfs_node_free(parent);
  return rc;
}

static int vfs_mknod_impl(const char *path, uint32_t mode, uint32_t rdev, int keep_type) {
  if (!path)
    return -EINVAL;

  char base[VFS_PATH_MAX];
  int rc;
  vfs_node_t *parent = resolve_parent(path, base, sizeof(base), &rc);
  if (!parent)
    return rc;

  int acc = vfs_check_access(parent, VFS_W_OK | VFS_X_OK);
  if (acc != 0) {
    vfs_node_free(parent);
    return acc;
  }
  if (!parent->ops || !parent->ops->mknod) {
    vfs_node_free(parent);
    return -EPERM;
  }
  rc = parent->ops->mknod(parent, base, keep_type ? mode : (mode & 07777), rdev);
  vfs_node_free(parent);
  return rc;
}

int vfs_mknod(const char *path, uint32_t mode, uint32_t rdev) {
  return vfs_mknod_impl(path, mode, rdev, 0);
}
int vfs_mknod_raw(const char *path, uint32_t mode, uint32_t rdev) {
  return vfs_mknod_impl(path, mode, rdev, 1);
}

int vfs_mkdir(const char *path, uint32_t mode) {
  if (!path)
    return -EINVAL;

  char base[VFS_PATH_MAX];
  int rc;
  vfs_node_t *parent = resolve_parent(path, base, sizeof(base), &rc);
  if (!parent)
    return rc;

  // [3.4.d] Requerir W+X en el directorio padre.
  int acc = vfs_check_access(parent, VFS_W_OK | VFS_X_OK);
  if (acc != 0) {
    // Como Linux: si ya existe es EEXIST aunque no se pueda escribir en el padre
    // (mkdir -p de "/tmp" como usuario daba EACCES y los AppImage no se
    // descomprimian).
    if (vfs_check_access(parent, VFS_X_OK) == 0) {
      vfs_node_t *old = vfs_lookup_nofollow(path);
      if (old) {
        vfs_node_free(old);
        acc = -EEXIST;
      }
    }
    vfs_node_free(parent);
    return acc;
  }

  if (!parent->ops || !parent->ops->mkdir) {
    vfs_node_free(parent);
    return -EROFS;
  }
  rc = parent->ops->mkdir(parent, base, mode & 07777);
  vfs_node_free(parent);
  return rc;
}

static int sticky_check(vfs_node_t *parent, const char *path);

int vfs_unlink(const char *path) {
  if (!path)
    return -EINVAL;

  char base[VFS_PATH_MAX];
  int rc;
  vfs_node_t *parent = resolve_parent(path, base, sizeof(base), &rc);
  if (!parent)
    return rc;

  // [3.4.d] Requerir W+X en el directorio padre.
  int acc = vfs_check_access(parent, VFS_W_OK | VFS_X_OK);
  if (acc != 0) {
    vfs_node_free(parent);
    return acc;
  }

  if (!parent->ops || !parent->ops->unlink) {
    vfs_node_free(parent);
    return -EROFS;
  }
  acc = sticky_check(parent, path);
  if (acc != 0) {
    vfs_node_free(parent);
    return acc;
  }
  rc = parent->ops->unlink(parent, base);
  vfs_node_free(parent);
  return rc;
}

int vfs_truncate(const char *path, uint64_t new_size) {
  if (!path)
    return -EINVAL;
  if (vfs_mount_flags(path) & VFS_MS_RDONLY)
    return -EROFS;

  int lerr;
  vfs_node_t *node = vfs_lookup_err(path, 0, &lerr);
  if (!node)
    return lerr;
  if (node->mflags & VFS_MS_RDONLY) { // por /proc/<pid>/root la ruta no lo dice
    vfs_node_free(node);
    return -EROFS;
  }
  if (node->flags & VFS_DIRECTORY) {
    vfs_node_free(node);
    return -EISDIR;
  }
  if (!node->ops || !node->ops->truncate) {
    vfs_node_free(node);
    return -EROFS;
  }
  int rc = node->ops->truncate(node, new_size);
  vfs_node_free(node);
  return rc;
}

// [3.3.c] Recolecta los basenames de las mounts cuyo padre es `norm`.
// Devuelve el número escrito en out_names (max MAX_SYNTH_MOUNTS).
#define MAX_SYNTH_MOUNTS 48

static size_t collect_child_mounts(const char *norm,
                                   char out_names[][VFS_PATH_MAX], size_t max) {
  size_t count = 0;
  size_t nlen = strlen(norm);
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  for (struct vfs_mount *m = NS_MOUNTS; m && count < max; m = m->next) {
    const char *mp = m->path;
    const char *base = NULL;

    if (nlen == 1 && norm[0] == '/') {
      if (mp[0] == '/' && mp[1] != '\0')
        base = mp + 1;
    } else {
      if (m->len > nlen && mp[nlen] == '/' && memcmp(mp, norm, nlen) == 0)
        base = mp + nlen + 1;
    }
    if (!base || base[0] == '\0')
      continue;

    // Solo hijos DIRECTOS: sin '/' en `base`.
    int has_slash = 0;
    for (const char *p = base; *p; p++) {
      if (*p == '/') {
        has_slash = 1;
        break;
      }
    }
    if (has_slash)
      continue;
    // Montajes apilados en la misma ruta: una sola entrada.
    int dup = 0;
    for (struct vfs_mount *o = NS_MOUNTS; o != m && !dup; o = o->next)
      dup = strcmp(o->path, mp) == 0;
    if (dup)
      continue;

    if (out_names) { // NULL: solo contar
      size_t bl = strlen(base);
      if (bl >= VFS_PATH_MAX)
        bl = VFS_PATH_MAX - 1;
      memcpy(out_names[count], base, bl);
      out_names[count][bl] = '\0';
    }
    count++;
  }
  spin_unlock_irqrestore(&g_mounts_lock, flags);
  return count;
}

// ---------------------------------------------------------------------------
// [4.1] vfs_statfs: busca el mount más específico y delega en fs->statfs.
// ---------------------------------------------------------------------------
extern uint64_t fs_dev_id(const void *fs); // syscall.c

int vfs_statfs(const char *path, struct vfs_statfs *out) {
  if (!path || !out)
    return -EINVAL;
  char norm[VFS_PATH_MAX];
  int rc = normalize_path(path, norm, sizeof(norm));
  if (rc != 0)
    return rc;

  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  struct vfs_mount *best = mount_best(norm, strlen(norm));
  if (!best) {
    spin_unlock_irqrestore(&g_mounts_lock, flags);
    return -ENOENT;
  }
  vfs_fs_ops_t *ops = best->ops;
  void *fs_priv = best->fs_priv;
  unsigned long mflags = best->mflags;
  __atomic_fetch_add(&g_fs_ops_inflight, 1, __ATOMIC_ACQ_REL);
  int pinned = ops == fuse_get_vfs_ops();
  if (pinned) {
    fuse_pin(fs_priv);
    fs_op_done();
  }
  spin_unlock_irqrestore(&g_mounts_lock, flags);

  memset(out, 0, sizeof(*out));
  if (ops && ops->statfs) {
    rc = ops->statfs(fs_priv, out);
    if (pinned)
      fuse_unpin(fs_priv);
    else
      fs_op_done();
    if (rc != 0)
      return rc;
  } else {
    fs_op_done();
    // FS sin statfs propio (p. ej. debugfs de un .kur): valores neutros.
    out->f_type = 0x64626720; // DEBUGFS_MAGIC
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_namelen = 255;
  }
  if (out->f_frsize == 0)
    out->f_frsize = out->f_bsize;
  out->f_flags = mflags & (VFS_MS_RDONLY | VFS_MS_NOSUID | VFS_MS_NODEV |
                           VFS_MS_NOEXEC | VFS_MS_SYNCHRONOUS | VFS_MS_NOATIME);
  // Identificador de FS estable (el mismo que usa st_dev).
  out->f_fsid = fs_dev_id(ops);
  return 0;
}

int vfs_readdir_node_c(vfs_node_t *node, uint64_t index, vfs_rd_cursor_t *cur,
                       vfs_dirent_t *out) {
  if (!node || !out)
    return -EINVAL;
  if (!(node->flags & VFS_DIRECTORY))
    return -ENOTDIR;

  // Lo normal (sin mounts hijas): delegar sin reservar 8 KiB del heap por
  // cada entrada, que era lo que hacia lento getdents64.
  if (collect_child_mounts(node->name, NULL, MAX_SYNTH_MOUNTS) == 0) {
    if (!node->ops || !node->ops->readdir) {
      out->name[0] = '\0';
      out->type = 0;
      out->size = 0;
      return 0;
    }
    return node->ops->readdir(node, index, out);
  }

  char (*mount_names)[VFS_PATH_MAX] =
      (char (*)[VFS_PATH_MAX])kmalloc(MAX_SYNTH_MOUNTS * VFS_PATH_MAX);
  if (!mount_names)
    return -ENOMEM;
  size_t mount_count =
      collect_child_mounts(node->name, mount_names, MAX_SYNTH_MOUNTS);

  if (index < mount_count) {
    size_t bl = strlen(mount_names[index]);
    if (bl >= sizeof(out->name))
      bl = sizeof(out->name) - 1;
    memcpy(out->name, mount_names[index], bl);
    out->name[bl] = '\0';
    out->type = VFS_DIRECTORY;
    out->size = 0;
    kfree(mount_names);
    return 0;
  }

  if (!node->ops || !node->ops->readdir) {
    out->name[0] = '\0';
    out->type = 0;
    out->size = 0;
    kfree(mount_names);
    return 0;
  }

  // Sin mounts hijas no hay que filtrar ni renumerar entradas. Delegar
  // directamente evita recorrer 0..index por cada readdir(index), lo que
  // convertía getdents64 en O(n²) incluso con un FS que indexa rápido.
  if (mount_count == 0) {
    int rc = node->ops->readdir(node, index, out);
    kfree(mount_names);
    return rc;
  }

  // Delegamos al FS saltando entries cuya basename coincida con una
  // mount (ya la servimos arriba). Búsqueda lineal — los directorios
  // tienen pocas entradas.
  uint64_t inner = index - mount_count;
  uint64_t seen = 0;
  uint64_t probe = 0;

  // Si el llamante viene leyendo en secuencia, seguimos donde lo dejó
  // en vez de re-recorrer el FS desde 0.
  if (cur && cur->valid && cur->inner == inner) {
    seen = inner;
    probe = cur->probe;
  }

  for (;;) {
    vfs_dirent_t e;
    int rc = node->ops->readdir(node, probe, &e);
    if (rc != 0) {
      kfree(mount_names);
      return rc;
    }
    if (e.name[0] == '\0') {
      out->name[0] = '\0';
      out->type = 0;
      out->size = 0;
      kfree(mount_names);
      return 0;
    }
    probe++;

    int shadowed = 0;
    for (size_t i = 0; i < mount_count; i++) {
      if (strcmp(e.name, mount_names[i]) == 0) {
        shadowed = 1;
        break;
      }
    }
    if (shadowed)
      continue;

    if (seen == inner) {
      *out = e;
      if (cur) {
        cur->valid = 1;
        cur->inner = inner + 1;
        cur->probe = probe;
      }
      kfree(mount_names);
      return 0;
    }
    seen++;
  }
}

// ---------------------------------------------------------------------------
// getdents64 por lotes. Las posiciones 0..MAX_SYNTH_MOUNTS-1 son los mounts que
// cuelgan del directorio; de ahi en adelante, la del FS mas ese margen.
// ---------------------------------------------------------------------------
struct gd_ctx {
  vfs_dirctx_t c;
  uint8_t *buf;
  size_t size, off;
  int full, dots;
  size_t nm; // mounts hijos: tapan a las entradas del FS del mismo nombre
  char (*mnt)[VFS_PATH_MAX];
};
static uint8_t gd_dtype(uint32_t t) {
  switch (t) {
  case VFS_DIRECTORY: return 4;   // DT_DIR
  case VFS_CHARDEVICE: return 2;  // DT_CHR
  case VFS_SYMLINK_ENT: return 10; // DT_LNK
  case VFS_FIFO_ENT: return 1;
  case VFS_SOCK_ENT: return 12;
  case VFS_BLK_ENT: return 6;
  default: return 8; // DT_REG
  }
}
#define GD_BASE (MAX_SYNTH_MOUNTS + 2) // mounts, ".", ".." y lo del FS
static int gd_put(struct gd_ctx *g, const char *name, size_t nl, uint64_t ino,
                  uint32_t type, uint64_t next) {
  size_t rl = (19 + nl + 1 + 7) & ~(size_t)7;
  if (g->off + rl > g->size) {
    g->full = 1;
    return 1;
  }
  uint8_t *d = g->buf + g->off;
  *(uint64_t *)(void *)(d + rl - 8) = 0; // relleno del final
  *(uint64_t *)(void *)d = ino;
  *(uint64_t *)(void *)(d + 8) = next;
  *(uint16_t *)(void *)(d + 16) = (uint16_t)rl;
  d[18] = gd_dtype(type);
  memcpy(d + 19, name, nl);
  d[19 + nl] = '\0';
  g->off += rl;
  return 0;
}
static int gd_emit(vfs_dirctx_t *c, const char *name, size_t nl, uint64_t ino,
                   uint32_t type, uint64_t next) {
  struct gd_ctx *g = (struct gd_ctx *)c;
  if (g->dots && name[0] == '.' && (nl == 1 || (nl == 2 && name[1] == '.')))
    return 0; // ya los ha dado vfs_getdents
  for (size_t i = 0; i < g->nm; i++)
    if (strncmp(g->mnt[i], name, nl) == 0 && g->mnt[i][nl] == '\0')
      return 0;
  return gd_put(g, name, nl, ino, type, next + GD_BASE);
}

int64_t vfs_getdents(vfs_node_t *dir, uint64_t *pos, void *buf, size_t size) {
  if (!dir || !(dir->flags & VFS_DIRECTORY))
    return -ENOTDIR;
  struct gd_ctx g = {.c.emit = gd_emit, .buf = buf, .size = size};
  uint64_t p = *pos;
  int64_t rc = 0;
  if (collect_child_mounts(dir->name, NULL, MAX_SYNTH_MOUNTS)) {
    g.mnt = (char (*)[VFS_PATH_MAX])kmalloc_dirty(MAX_SYNTH_MOUNTS * VFS_PATH_MAX);
    if (!g.mnt)
      return -ENOMEM;
    g.nm = collect_child_mounts(dir->name, g.mnt, MAX_SYNTH_MOUNTS);
    while (p < g.nm) {
      if (gd_put(&g, g.mnt[p], strlen(g.mnt[p]), p + 1, VFS_DIRECTORY, p + 1))
        goto out;
      p++;
    }
  }
  if (p < MAX_SYNTH_MOUNTS)
    p = MAX_SYNTH_MOUNTS;
  // "." y "..": los FS de memoria no los guardan; ext2 si, con sus inodos.
  g.dots = !dir->fs || !dir->fs->name || strcmp(dir->fs->name, "ext2") != 0;
  for (; p < GD_BASE; p++)
    if (g.dots && gd_put(&g, "..", p - MAX_SYNTH_MOUNTS + 1,
                         dir->inode ? dir->inode : 1, VFS_DIRECTORY, p + 1))
      goto out;
  g.c.pos = p - GD_BASE;
  vfs_iterate_fn it = iterate_of(dir->ops);
  if (it) {
    rc = it(dir, &g.c);
  } else if (dir->ops && dir->ops->readdir) {
    vfs_dirent_t e;
    for (;;) {
      rc = dir->ops->readdir(dir, g.c.pos, &e);
      if (rc != 0 || !e.name[0])
        break;
      size_t nl = 0;
      while (nl < sizeof(e.name) && e.name[nl])
        nl++;
      if (gd_emit(&g.c, e.name, nl, g.c.pos + 1, e.type, g.c.pos + 1))
        break;
      g.c.pos++;
    }
  }
  p = g.c.pos + GD_BASE;
out:
  if (g.mnt)
    kfree(g.mnt);
  *pos = p;
  if (g.off)
    return (int64_t)g.off;
  return rc < 0 ? rc : g.full ? -EINVAL : 0;
}

int vfs_readdir_node(vfs_node_t *node, uint64_t index, vfs_dirent_t *out) {
  return vfs_readdir_node_c(node, index, NULL, out);
}

int vfs_readdir(const char *path, uint64_t index, vfs_dirent_t *out) {
  if (!path || !out)
    return -EINVAL;
  int lerr;
  vfs_node_t *node = vfs_lookup_err(path, 0, &lerr);
  if (!node)
    return lerr;
  int rc = vfs_readdir_node(node, index, out);
  vfs_node_free(node);
  return rc;
}

int vfs_rename(const char *oldpath, const char *newpath) {
  if (!oldpath || !newpath)
    return -EINVAL;

  char src_base[VFS_PATH_MAX];
  char dst_base[VFS_PATH_MAX];
  int rc;

  vfs_node_t *src_parent =
      resolve_parent(oldpath, src_base, sizeof(src_base), &rc);
  if (!src_parent)
    return rc;

  vfs_node_t *dst_parent =
      resolve_parent(newpath, dst_base, sizeof(dst_base), &rc);
  if (!dst_parent) {
    vfs_node_free(src_parent);
    return rc;
  }

  if (src_parent->fs != dst_parent->fs) {
    vfs_node_free(src_parent);
    vfs_node_free(dst_parent);
    return -EXDEV;
  }

  if (!src_parent->ops || !src_parent->ops->rename) {
    vfs_node_free(src_parent);
    vfs_node_free(dst_parent);
    return -EROFS;
  }

  // [U1.2] Permisos de directorio y sticky (origen y, si existe, destino).
  rc = vfs_check_access(src_parent, VFS_W_OK | VFS_X_OK);
  if (rc == 0 && dst_parent != src_parent)
    rc = vfs_check_access(dst_parent, VFS_W_OK | VFS_X_OK);
  if (rc == 0)
    rc = sticky_check(src_parent, oldpath);
  if (rc == 0)
    rc = sticky_check(dst_parent, newpath);
  if (rc != 0) {
    vfs_node_free(src_parent);
    vfs_node_free(dst_parent);
    return rc;
  }

  rc = src_parent->ops->rename(src_parent, src_base, dst_parent, dst_base);
  vfs_node_free(src_parent);
  vfs_node_free(dst_parent);
  return rc;
}

// ---------------------------------------------------------------------------
// [3.1] readlink / symlink.
// ---------------------------------------------------------------------------
int vfs_readlink(const char *path, char *buf, size_t bufsize) {
  if (!path || !buf || bufsize == 0)
    return -EINVAL;

  int lerr;
  vfs_node_t *node = vfs_lookup_err(path, 1, &lerr);
  if (!node)
    return lerr;
  if (!node->is_symlink) {
    vfs_node_free(node);
    return -EINVAL;
  }

  int rc;
  if (node->ops && node->ops->readlink) {
    rc = node->ops->readlink(node, buf, bufsize);
  } else {
    size_t n = strlen(node->link_target);
    if (n >= bufsize)
      n = bufsize - 1;
    memcpy(buf, node->link_target, n);
    buf[n] = '\0';
    rc = (int)n;
  }
  vfs_node_free(node);
  return rc;
}

// ---------------------------------------------------------------------------
// [4.2] vfs_utimes: aplica mtime al nodo. Si el FS no lo soporta, 0.
// ---------------------------------------------------------------------------
int vfs_utimes(const char *path, int64_t mtime_sec) {
  if (!path)
    return -EINVAL;
  if (vfs_mount_flags(path) & VFS_MS_RDONLY)
    return -EROFS;
  vfs_node_t *node = vfs_lookup_nofollow(path);
  if (!node) {
    return -ENOENT;
  }
  if (node->mflags & VFS_MS_RDONLY) { // por /proc/<pid>/root la ruta no lo dice
    vfs_node_free(node);
    return -EROFS;
  }
  int rc = 0;
  if (node->ops && node->ops->utimes)
    rc = node->ops->utimes(node, mtime_sec);
  vfs_node_free(node);
  return rc;
}

int vfs_symlink(const char *target, const char *linkpath) {
  if (!target || !linkpath)
    return -EINVAL;

  char base[VFS_PATH_MAX];
  int rc;
  vfs_node_t *parent = resolve_parent(linkpath, base, sizeof(base), &rc);
  if (!parent)
    return rc;

  if (!parent->ops || !parent->ops->symlink) {
    vfs_node_free(parent);
    return -EROFS;
  }
  rc = parent->ops->symlink(parent, base, target);
  vfs_node_free(parent);
  return rc;
}

// ---------------------------------------------------------------------------
// [3.2] Hard link. Crea `newpath` apuntando al mismo inodo que `oldpath`.
//
// El FS destino debe implementar `.link`. Ningún FS de Aurora lo hace
// todavía, así que en la práctica siempre devuelve -EPERM/-EROFS. Pero
// la infraestructura queda lista para un ext2 o un tmpfs futuro.
// ---------------------------------------------------------------------------
int vfs_link(const char *oldpath, const char *newpath) {
  if (!oldpath || !newpath)
    return -EINVAL;

  char old_norm[VFS_PATH_MAX];
  char new_norm[VFS_PATH_MAX];
  if (normalize_path(oldpath, old_norm, sizeof(old_norm)) != 0)
    return -EINVAL;
  if (normalize_path(newpath, new_norm, sizeof(new_norm)) != 0)
    return -EINVAL;
  if (strcmp(old_norm, new_norm) == 0)
    return -EEXIST;

  int lerr;
  // Como Linux: link() enlaza el propio symlink, no su destino.
  vfs_node_t *target = vfs_lookup_err(old_norm, 1, &lerr);
  if (!target)
    return lerr;
  if (target->flags & VFS_DIRECTORY) {
    vfs_node_free(target);
    return -EPERM; // Linux: EPERM para hard link a directorio
  }

  char new_base[VFS_PATH_MAX];
  int rc;
  vfs_node_t *parent =
      resolve_parent(new_norm, new_base, sizeof(new_base), &rc);
  if (!parent) {
    vfs_node_free(target);
    return rc;
  }

  // El FS destino decide. Sin `.link` → EPERM (como FAT32 en Linux).
  // Los FS RO (tarfs) implementan `.link` devolviendo -EROFS.
  if (!parent->ops || !parent->ops->link) {
    vfs_node_free(parent);
    vfs_node_free(target);
    return -EPERM;
  }

  rc = parent->ops->link(parent, new_base, target);
  vfs_node_free(parent);
  vfs_node_free(target);
  return rc;
}

// ---------------------------------------------------------------------------
// [3.4.c] chmod / chown.
//
// Comprobación de permisos contra el proceso actual:
//   - root (euid==0): puede todo.
//   - owner (euid == node->uid): puede cambiar bits 0777.
//   - nadie más.
//
// Los bits S_ISUID/S_ISGID solo los puede poner root (versión
// simplificada de Linux con CAP_FSETID). Un no-root que los tenga en
// un fichero puede quitárselos.
// ---------------------------------------------------------------------------
int vfs_chmod(const char *path, uint32_t mode) {
  process_t *proc = process_current();
  if (!proc)
    return -EPERM;
  if (path && (vfs_mount_flags(path) & VFS_MS_RDONLY))
    return -EROFS;

  int lerr;
  vfs_node_t *node = vfs_lookup_err(path, 1, &lerr);
  if (!node)
    return lerr;
  if (node->mflags & VFS_MS_RDONLY) { // por /proc/<pid>/root la ruta no lo dice
    vfs_node_free(node);
    return -EROFS;
  }

  int is_root = cap_raised(proc, CAP_FOWNER);
  int is_owner = (proc->euid == node->uid);

  if (!is_root && !is_owner) {
    vfs_node_free(node);
    return -EPERM;
  }

  uint32_t filtered = mode & 07777;
  if (!is_root && (filtered & (S_ISUID | S_ISGID))) {
    // Un no-root solo puede mantener esos bits si ya los tenía.
    uint32_t already = node->mode & (S_ISUID | S_ISGID);
    if ((filtered & (S_ISUID | S_ISGID)) != already) {
      vfs_node_free(node);
      return -EPERM;
    }
  }

  if (!node->ops || !node->ops->chmod) {
    vfs_node_free(node);
    return -EROFS;
  }
  int rc = node->ops->chmod(node, filtered);
  if (rc == 0)
    node->mode = (node->mode & S_IFMT) | filtered;
  vfs_node_free(node);
  return rc;
}

// [U1.5] Reglas de chown(2) de Linux sin capabilities: root puede todo; el
// dueño solo puede cambiar el grupo a uno al que pertenece (uid sin cambio).
static int chown_permitted(process_t *proc, vfs_node_t *node, uint32_t uid,
                           uint32_t gid) {
  if (cap_raised(proc, CAP_CHOWN))
    return 0;
  if (proc->fsuid != node->uid)
    return -EPERM;
  if (uid != (uint32_t)-1 && uid != node->uid)
    return -EPERM;
  if (gid != (uint32_t)-1 && gid != node->gid) {
    int ok = (gid == proc->fsgid || gid == proc->egid || gid == proc->gid);
    for (int i = 0; !ok && i < proc->ngroups; i++)
      ok = (proc->groups[i] == gid);
    if (!ok)
      return -EPERM;
  }
  return 0;
}

// Un chown con éxito sobre un fichero regular borra setuid (y setgid si hay
// bit de ejecución de grupo), como Linux.
static void chown_clear_suid(vfs_node_t *node) {
  if ((node->mode & S_IFMT) != S_IFREG)
    return;
  uint32_t clear = S_ISUID;
  if (node->mode & 0010)
    clear |= S_ISGID;
  if (!(node->mode & clear))
    return;
  uint32_t nm = node->mode & 07777 & ~clear;
  if (node->ops && node->ops->chmod && node->ops->chmod(node, nm) == 0)
    node->mode = (node->mode & S_IFMT) | nm;
}

int vfs_chown(const char *path, uint32_t uid, uint32_t gid) {
  process_t *proc = process_current();
  if (!proc)
    return -EPERM;
  if (path && (vfs_mount_flags(path) & VFS_MS_RDONLY))
    return -EROFS;

  int lerr;
  vfs_node_t *node = vfs_lookup_err(path, 1, &lerr);
  if (!node)
    return lerr;
  if (node->mflags & VFS_MS_RDONLY) { // por /proc/<pid>/root la ruta no lo dice
    vfs_node_free(node);
    return -EROFS;
  }
  int perm = chown_permitted(proc, node, uid, gid);
  if (perm != 0) {
    vfs_node_free(node);
    return perm;
  }

  if (!node->ops || !node->ops->chown) {
    vfs_node_free(node);
    return -EROFS;
  }
  int rc = node->ops->chown(node, uid, gid);
  if (rc == 0) {
    if (uid != (uint32_t)-1)
      node->uid = uid;
    if (gid != (uint32_t)-1)
      node->gid = gid;
    chown_clear_suid(node);
  }
  vfs_node_free(node);
  return rc;
}

int vfs_fchmod(file_descriptor_t *f, uint32_t mode) {
  if (!f || !f->node)
    return -EBADF;
  process_t *proc = process_current();
  if (!proc)
    return -EPERM;

  int is_root = cap_raised(proc, CAP_FOWNER);
  int is_owner = (proc->euid == f->node->uid);
  if (!is_root && !is_owner)
    return -EPERM;

  uint32_t filtered = mode & 07777;
  if (!is_root && (filtered & (S_ISUID | S_ISGID))) {
    uint32_t already = f->node->mode & (S_ISUID | S_ISGID);
    if ((filtered & (S_ISUID | S_ISGID)) != already)
      return -EPERM;
  }

  if (!f->node->ops || !f->node->ops->chmod)
    return -EROFS;
  int rc = f->node->ops->chmod(f->node, filtered);
  if (rc == 0)
    f->node->mode = (f->node->mode & S_IFMT) | filtered;
  return rc;
}

int vfs_fchown(file_descriptor_t *f, uint32_t uid, uint32_t gid) {
  if (!f || !f->node)
    return -EBADF;
  process_t *proc = process_current();
  if (!proc)
    return -EPERM;
  int perm = chown_permitted(proc, f->node, uid, gid);
  if (perm != 0)
    return perm;

  if (!f->node->ops || !f->node->ops->chown)
    return -EROFS;
  int rc = f->node->ops->chown(f->node, uid, gid);
  if (rc == 0) {
    if (uid != (uint32_t)-1)
      f->node->uid = uid;
    if (gid != (uint32_t)-1)
      f->node->gid = gid;
    chown_clear_suid(f->node);
  }
  return rc;
}

// ---------------------------------------------------------------------------
// [3.4.d] Comprobación de permisos POSIX.
//
// Reglas (sin capabilities, como Linux sin CAP_DAC_*):
//   - root (euid == 0): bypass total. El bit X de execve se comprueba
//     aparte en process_execve_prepare.
//   - owner (euid == node->uid): bits (mode >> 6) & 7.
//   - group (egid == node->gid, o node->gid en groups[]): (mode >> 3) & 7.
//   - other: mode & 7.
//
// No sigue symlinks: se llama con el nodo ya resuelto por vfs_lookup.
// ---------------------------------------------------------------------------
static int check_access_ids(vfs_node_t *node, int mask, uint32_t uid,
                            uint32_t gid) {
  if (!node)
    return -EINVAL;
  if (mask == VFS_F_OK || node->no_perm_check)
    return 0;

  process_t *proc = process_current();
  // Contexto kernel (tests, kmain_task): permitir.
  if (!proc)
    return 0;

  // CAP_DAC_OVERRIDE (root la tiene siempre salvo que la suelte).
  if (uid == 0 && cap_raised(proc, CAP_DAC_OVERRIDE))
    return 0;

  uint32_t bits;
  if (uid == node->uid) {
    bits = (node->mode >> 6) & 7;
  } else {
    int in_group = (gid == node->gid);
    for (int i = 0; !in_group && i < proc->ngroups; i++) {
      if (proc->groups[i] == node->gid)
        in_group = 1;
    }
    bits = in_group ? ((node->mode >> 3) & 7) : (node->mode & 7);
  }

  uint32_t need = 0;
  if (mask & VFS_R_OK)
    need |= 4;
  if (mask & VFS_W_OK)
    need |= 2;
  if (mask & VFS_X_OK)
    need |= 1;

  if ((bits & need) == need)
    return 0;
  // [U6] DAC por capacidad para no-root (y root sin DAC_OVERRIDE).
  {
    int is_dir = (node->flags & VFS_DIRECTORY) != 0;
    uint32_t rest = need & ~(bits & need);
    if (cap_raised(proc, CAP_DAC_OVERRIDE)) {
      if (!(rest & 1) || is_dir || (node->mode & 0111))
        return 0;
    }
    if (cap_raised(proc, CAP_DAC_READ_SEARCH)) {
      if ((rest & ~5u) == 0 && (!(rest & 1) || is_dir))
        return 0;
    }
  }
  return -EACCES;
}

// [U1.1] Acceso del sistema de ficheros: Linux usa fsuid/fsgid (que siguen
// al euid/egid salvo que se use setfsuid/setfsgid).
int vfs_check_access(vfs_node_t *node, int mask) {
  process_t *proc = process_current();
  if (!proc)
    return node ? 0 : -EINVAL;
  return check_access_ids(node, mask, proc->fsuid, proc->fsgid);
}

// [U1.1] access(2)/faccessat(2): usan el uid/gid REAL.
int vfs_check_access_real(vfs_node_t *node, int mask) {
  process_t *proc = process_current();
  if (!proc)
    return node ? 0 : -EINVAL;
  return check_access_ids(node, mask, proc->uid, proc->gid);
}

// [U1.2] Bit sticky: en un directorio con S_ISVTX solo el dueño del fichero,
// el dueño del directorio o root pueden borrar/renombrar la entrada.
// Devuelve 0 si se permite, -EPERM si no. `path` es la entrada afectada.
static int sticky_check(vfs_node_t *parent, const char *path) {
  process_t *proc = process_current();
  if (!proc || !parent || !(parent->mode & S_ISVTX))
    return 0;
  if (cap_raised(proc, CAP_FOWNER) || proc->fsuid == parent->uid)
    return 0;
  vfs_node_t *child = vfs_lookup_nofollow(path);
  if (!child)
    return 0; // no existe: lo resolverá la operación (ENOENT)
  int owner = (child->uid == proc->fsuid);
  vfs_node_free(child);
  return owner ? 0 : -EPERM;
}

// ===========================================================================
// Free de nodo
// ===========================================================================
// ---------------------------------------------------------------------------
// [2.4] Refcount de vfs_node_t.
//
// Convención: el nodo devuelto por vfs_lookup() llega con ref_count=0.
// El llamante es dueño de ese "ref primario" y debe soltarlo con
// vfs_node_free(). Cada consumidor adicional (exe_file, vma->file_node,
// etc.) hace vfs_node_ref() — incrementa ref_count — y suelta con
// vfs_node_free(). El nodo se libera cuando el último dueño llama a
// vfs_node_free() con ref_count ya en 0.
// ---------------------------------------------------------------------------
void vfs_node_ref(vfs_node_t *node) {
  if (!node)
    return;
  if (node == &stdin_node || node == &stdout_node || node == &stderr_node)
    return;
  __atomic_fetch_add(&node->ref_count, 1, __ATOMIC_ACQ_REL);
}

void vfs_node_free(vfs_node_t *node) {
  if (!node)
    return;
  if (node == &stdin_node || node == &stdout_node || node == &stderr_node)
    return;

  // vfs_lookup() entrega el nodo con ref_count=1 (ref primaria). Cada
  // consumidor extra (exe_file, vma->file_node, ...) hace vfs_node_ref()
  // y suelta con vfs_node_free(). El nodo se destruye cuando el
  // contador llega a 0.
  //
  // ANTES: `if (new_rc >= 0) return;` → como el contador empezaba en 1,
  // siempre salía por aquí y nunca se hacía kfree. Todos los nodos se
  // filtraban, y al reutilizar el SLAB la mount table quedaba con
  // fs_priv apuntando a memoria ajena.
  int new_rc = __atomic_sub_fetch(&node->ref_count, 1, __ATOMIC_ACQ_REL);
  if (new_rc > 0)
    return;
  if (new_rc < 0) {
    LOG_ERR("[VFS] vfs_node_free: ref_count underflow en %p name='%s'",
            (void *)node, node->name);
    return;
  }
  if (node->ops && node->ops->close)
    node->ops->close(node);
  kfree(node);
}

// ===========================================================================
// read_all
// ===========================================================================
int vfs_read_all(const char *path, void **out_buf, size_t *out_size) {
  if (!path || !out_buf || !out_size)
    return -EINVAL;
  *out_buf = NULL;
  *out_size = 0;

  int lerr;
  vfs_node_t *node = vfs_lookup_err(path, 0, &lerr);
  if (!node)
    return lerr;
  if (node->flags & VFS_DIRECTORY) {
    vfs_node_free(node);
    return -EISDIR;
  }
  if (!node->ops || !node->ops->read) {
    vfs_node_free(node);
    return -EIO;
  }

  size_t size = node->size;
  if (size == 0) {
    vfs_node_free(node);
    return -EINVAL;
  }

  void *buf = kmalloc(size);
  if (!buf) {
    vfs_node_free(node);
    return -ENOMEM;
  }

  int64_t n = node->ops->read(node, 0, size, buf);
  vfs_node_free(node);
  if (n < 0 || (size_t)n != size) {
    kfree(buf);
    return -EIO;
  }

  *out_buf = buf;
  *out_size = size;
  return 0;
}

// ===========================================================================
// devfs: sistema de ficheros virtual para /dev.
//
// Registra nodos estáticos en una tabla. readdir del directorio raíz
// devuelve los nombres de la tabla. Los nodos se construyen on-demand
// en cada lookup.
// ===========================================================================

static int64_t dev_null_read(vfs_node_t *node, uint64_t offset, size_t size,
                             void *buf) {
  (void)node;
  (void)offset;
  (void)size;
  (void)buf;
  return 0;
}

static int64_t dev_null_write(vfs_node_t *node, uint64_t offset, size_t size,
                              const void *buf) {
  (void)node;
  (void)offset;
  (void)buf;
  return (int64_t)size;
}

static vfs_ops_t dev_null_ops = {
    .read = dev_null_read,
    .write = dev_null_write,
};

static int64_t dev_zero_read(vfs_node_t *node, uint64_t offset, size_t size,
                             void *buf) {
  (void)node;
  (void)offset;
  if (!buf)
    return -EINVAL;
  memset(buf, 0, size);
  return (int64_t)size;
}

static int64_t dev_zero_write(vfs_node_t *node, uint64_t offset, size_t size,
                              const void *buf) {
  (void)node;
  (void)offset;
  (void)buf;
  return (int64_t)size;
}

static vfs_ops_t dev_zero_ops = {
    .read = dev_zero_read,
    .write = dev_zero_write,
};

// /dev/full: lee ceros y toda escritura da ENOSPC. bubblewrap lo monta en cada
// sandbox y no arranca si falta.
static int64_t dev_full_write(vfs_node_t *node, uint64_t offset, size_t size,
                              const void *buf) {
  (void)node;
  (void)offset;
  (void)buf;
  return size ? -ENOSPC : 0;
}

static vfs_ops_t dev_full_ops = {
    .read = dev_zero_read,
    .write = dev_full_write,
};

// ---------------------------------------------------------------------------
// [dmesg] /dev/kmsg en formato Linux 3.5+:
//
//   <level>,<seq>,<timestamp_us>,<flags>;<message>\n
//
//   - Cada read() devuelve EXACTAMENTE un registro.
//   - node->offset_is_index = 1 → f->offset es el número de registro
//     (0 = primero). VFS lo incrementa en 1 tras cada read, no en bytes.
//   - Non-destructive: usa klog_snapshot() (peek).
// ---------------------------------------------------------------------------

// Extrae level y ts_us del prefijo "[  X.YYYYYY] LEVEL " de una línea
// del ring. Devuelve la longitud del prefijo consumido (bytes hasta el
// inicio del mensaje real), o 0 si no se reconoce.
static size_t kmsg_parse_prefix(const char *line, size_t line_len,
                                int *out_level, uint64_t *out_ts_us) {
  *out_level = 6;
  *out_ts_us = 0;
  if (line_len < 12 || line[0] != '[')
    return 0;

  size_t close = 1;
  while (close < line_len && line[close] != ']')
    close++;
  if (close >= line_len)
    return 0;

  uint64_t sec = 0, us = 0;
  int seen_dot = 0, us_digits = 0;
  for (size_t i = 1; i < close; i++) {
    char c = line[i];
    if (c >= '0' && c <= '9') {
      if (!seen_dot) {
        sec = sec * 10 + (uint64_t)(c - '0');
      } else if (us_digits < 6) {
        us = us * 10 + (uint64_t)(c - '0');
        us_digits++;
      }
    } else if (c == '.') {
      seen_dot = 1;
    }
  }
  while (us_digits < 6) {
    us *= 10;
    us_digits++;
  }
  *out_ts_us = sec * 1000000ULL + us;

  size_t p = close + 1;
  while (p < line_len && line[p] == ' ')
    p++;

  struct {
    const char *s;
    int lvl;
  } map[] = {
      {"PANIC", 0}, {"ERROR", 3}, {"ERR", 3},   {"WARN", 4},
      {"INFO", 6},  {"DEBUG", 7}, {"TRACE", 7},
  };
  int matched = 0;
  for (size_t k = 0; k < sizeof(map) / sizeof(map[0]); k++) {
    size_t L = 0;
    while (map[k].s[L])
      L++;
    if (p + L > line_len)
      continue;
    int ok = 1;
    for (size_t j = 0; j < L; j++) {
      if (line[p + j] != map[k].s[j]) {
        ok = 0;
        break;
      }
    }
    if (ok) {
      *out_level = map[k].lvl;
      p += L;
      matched = 1;
      break;
    }
  }
  if (matched) {
    while (p < line_len && line[p] == ' ')
      p++;
  }
  return p;
}

static int64_t dev_kmsg_read(vfs_node_t *node, uint64_t offset, size_t size,
                             void *buf) {
  (void)node;
  if (!buf || size == 0)
    return 0;

  // Snapshot del ring completo (no consume). klog_peek copia a un buffer
  // del kernel sin tocar el ring.
  const size_t SNAP_CAP = 64 * 1024; // > KLOG_RING_SIZE (16384)
  char *snap = (char *)kmalloc(SNAP_CAP);
  if (!snap)
    return -ENOMEM;
  // `offset` es la secuencia absoluta del registro; la primera línea del
  // ring tiene la secuencia klog_lines_gone(). Se repite si el ring rota
  // mientras se copia.
  size_t snap_len;
  uint64_t first;
  do {
    first = klog_lines_gone();
    snap_len = klog_snapshot(snap, SNAP_CAP);
  } while (first != klog_lines_gone());
  if (offset < first) {
    // Registros ya sobrescritos: como Linux, EPIPE (el lector se recoloca
    // con SEEK_DATA).
    kfree(snap);
    return -EPIPE;
  }
  if (snap_len == 0) {
    kfree(snap);
    return 0;
  }

  // Avanzar a la línea de secuencia `offset`.
  const char *p = snap;
  const char *end = snap + snap_len;
  uint64_t idx = first;
  while (idx < offset && p < end) {
    while (p < end && *p != '\n')
      p++;
    if (p < end)
      p++;
    idx++;
  }
  if (p >= end) {
    kfree(snap);
    return 0;
  }

  const char *line_end = p;
  while (line_end < end && *line_end != '\n')
    line_end++;
  size_t line_len = (size_t)(line_end - p);

  int level = 6;
  uint64_t ts_us = 0;
  size_t body_off = kmsg_parse_prefix(p, line_len, &level, &ts_us);
  const char *body = p + body_off;
  size_t body_len = line_len - body_off;

  // Construir "<level>,<seq>,<ts_us>,0;<body>\n".
  size_t cap = 64 + body_len + 2;
  char *rec = (char *)kmalloc(cap);
  if (!rec) {
    kfree(snap);
    return -ENOMEM;
  }

  int h = 0;
  rec[h++] = (char)('0' + (level & 7));
  rec[h++] = ',';

  uint64_t seq = offset;
  {
    char t[24];
    int n = 0;
    if (seq == 0)
      t[n++] = '0';
    while (seq) {
      t[n++] = (char)('0' + (seq % 10));
      seq /= 10;
    }
    while (n > 0)
      rec[h++] = t[--n];
  }
  rec[h++] = ',';

  {
    char t[24];
    int n = 0;
    if (ts_us == 0)
      t[n++] = '0';
    while (ts_us) {
      t[n++] = (char)('0' + (ts_us % 10));
      ts_us /= 10;
    }
    while (n > 0)
      rec[h++] = t[--n];
  }
  rec[h++] = ',';
  rec[h++] = '0';
  rec[h++] = ';';

  for (size_t i = 0; i < body_len; i++)
    rec[h++] = body[i];
  rec[h++] = '\n';

  kfree(snap);

  // =========================================================================
  // [FIX] NO llamar a copy_to_user aquí.
  //
  // vfs_read_for_proc() nos pasa un buffer del KERNEL (kmalloc) y es
  // quien copia a userland después. Si hiciéramos copy_to_user aquí,
  // access_ok() fallaría al ver un puntero del kernel y devolveríamos
  // -EFAULT → "cat /dev/kmsg: Bad address".
  // =========================================================================
  size_t copy = (size_t)h;
  if (copy > size)
    copy = size;

  memcpy(buf, rec, copy);
  kfree(rec);
  return (int64_t)copy;
}

static int64_t dev_kmsg_write(vfs_node_t *node, uint64_t offset, size_t size,
                              const void *buf) {
  (void)node;
  (void)offset;
  if (!buf || size == 0)
    return 0;
  extern char g_strace_comm[32];
  if (size > 7 && memcmp(buf, "strace=", 7) == 0) {
    size_t n = size - 7;
    if (n > 31)
      n = 31;
    memcpy(g_strace_comm, (const char *)buf + 7, n);
    while (n && (g_strace_comm[n - 1] == 10 || g_strace_comm[n - 1] == 13))
      n--;
    g_strace_comm[n] = 0;
    return (int64_t)size;
  }
  if (size >= 5 && memcmp(buf, "tasks", 5) == 0) {
    extern void sched_dump_tasks(void);
    sched_dump_tasks();
    {
      extern uint64_t g_prof_ticks_user, g_prof_ticks_sys, g_prof_ticks_idle,
          g_prof_ticks_kthread, g_prof_sys_ticks[512], g_prof_wr_cyc[16], g_prof_wr_cnt[16],
          g_prof_wr_bytes[16];
      LOG_INFO("[PROF] ticks user=%lu sys=%lu kthread=%lu idle=%lu | en syscall: write=%lu ioctl=%lu execve=%lu openat=%lu | write n=%lu ioctl n=%lu",
               (unsigned long)g_prof_ticks_user, (unsigned long)g_prof_ticks_sys,
               (unsigned long)g_prof_ticks_kthread,
               (unsigned long)g_prof_ticks_idle,
               (unsigned long)g_prof_sys_ticks[1],
               (unsigned long)g_prof_sys_ticks[16],
               (unsigned long)g_prof_sys_ticks[59],
               (unsigned long)g_prof_sys_ticks[257],
               (unsigned long)prof_sys_read(1, NULL),
               (unsigned long)prof_sys_read(16, NULL));
      uint64_t f = klog_get_tsc_freq();
      if (!f)
        f = 1;
      for (int i = 0; i < 16; i++)
        if (g_prof_wr_cnt[i])
          LOG_INFO("[PROF] write tipo=%d n=%lu us=%lu bytes=%lu", i,
                   (unsigned long)g_prof_wr_cnt[i],
                   (unsigned long)(g_prof_wr_cyc[i] / (f / 1000000 ? f / 1000000 : 1)),
                   (unsigned long)g_prof_wr_bytes[i]);
    }
    return (int64_t)size;
  }
  klog_write_raw((const char *)buf, size);
  return (int64_t)size;
}

static vfs_ops_t dev_kmsg_ops = {
    .read = dev_kmsg_read,
    .write = dev_kmsg_write,
};

// ---------------------------------------------------------------------------
// [GIT] /dev/urandom y /dev/random.
//
// Muchas herramientas (git, gpg, openssl, python's os.urandom) leen de
// estos nodos para obtener entropía. Git, en particular, los usa para
// generar nombres de tempfiles (mks_tempfile → "tmp_obj_XXXXXX").
// Sin ellos, `git add` aborta con:
//   error: unable to get random bytes for temporary file:
//          No such file or directory
//
// Implementación: CSPRNG del kernel (random.c, ChaCha20).
// ---------------------------------------------------------------------------

static int64_t dev_urandom_read(vfs_node_t *node, uint64_t offset, size_t size,
                                void *buf) {
  (void)node;
  (void)offset;
  if (!buf)
    return -EINVAL;
  random_bytes(buf, size);
  return (int64_t)size;
}

static int64_t dev_urandom_write(vfs_node_t *node, uint64_t offset, size_t size,
                                 const void *buf) {
  (void)node;
  (void)offset;
  // Escribir en /dev/urandom aporta entropía (no la reemplaza), como en Linux.
  const uint8_t *p = (const uint8_t *)buf;
  for (size_t i = 0; p && i + 8 <= size && i < 4096; i += 8) {
    uint64_t v;
    memcpy(&v, p + i, 8);
    random_add_entropy(v);
  }
  return (int64_t)size;
}

static vfs_ops_t dev_urandom_ops = {
    .read = dev_urandom_read,
    .write = dev_urandom_write,
};

typedef struct {
  const char *name;
  vfs_ops_t *ops;
  uint32_t type;
  uint32_t rdev; // [4.4] (major << 8) | minor, 0 si no aplica
} devfs_entry_t;

// [PTY] readdir de /dev/pts: solo los slots en uso.
static int devfs_pts_readdir(vfs_node_t *dir, uint64_t index,
                             vfs_dirent_t *out) {
  (void)dir;
  if (!out)
    return -EINVAL;

  uint64_t seen = 0;
  for (int i = 0; i < PTY_MAX; i++) {
    if (!pty_is_in_use(i))
      continue;
    if (seen == index) {
      char tmp[8];
      int t = 0;
      int v = i;
      if (v == 0)
        tmp[t++] = '0';
      while (v > 0) {
        tmp[t++] = (char)('0' + v % 10);
        v /= 10;
      }
      int k = 0;
      while (t > 0 && k < (int)sizeof(out->name) - 1)
        out->name[k++] = tmp[--t];
      out->name[k] = '\0';
      out->type = VFS_CHARDEVICE;
      out->size = 0;
      return 0;
    }
    seen++;
  }
  out->name[0] = '\0';
  out->type = 0;
  out->size = 0;
  return 0;
}

static vfs_ops_t devfs_pts_dir_ops = {
    .readdir = devfs_pts_readdir,
};

// ---------------------------------------------------------------------------
// [FIX C] /dev/rtc — acceso al RTC CMOS vía ioctl.
// hwclock de BusyBox lo usa con RTC_RD_TIME (leer) y RTC_SET_TIME (escribir).
// ---------------------------------------------------------------------------
#define RTC_RD_TIME 0x80247009
#define RTC_SET_TIME 0x4024700a

struct rtc_time_user {
  int32_t tm_sec;
  int32_t tm_min;
  int32_t tm_hour;
  int32_t tm_mday;
  int32_t tm_mon;  // 0-11
  int32_t tm_year; // años desde 1900
  int32_t tm_wday;
  int32_t tm_yday;
  int32_t tm_isdst;
};

extern int rtc_read_datetime(rtc_datetime_t *out);
extern int rtc_set_datetime(const rtc_datetime_t *dt);

static int64_t dev_rtc_ioctl(vfs_node_t *node, unsigned long req,
                             uint64_t arg) {
  (void)node;
  if (req == RTC_RD_TIME) {
    if (!access_ok((void *)arg, sizeof(struct rtc_time_user)))
      return -EFAULT;
    rtc_datetime_t dt;
    if (!rtc_read_datetime(&dt))
      return -EIO;
    struct rtc_time_user rt = {
        .tm_sec = dt.second,
        .tm_min = dt.minute,
        .tm_hour = dt.hour,
        .tm_mday = dt.day,
        .tm_mon = dt.month - 1,
        .tm_year = dt.year - 1900,
        .tm_wday = 0,
        .tm_yday = 0,
        .tm_isdst = 0,
    };
    if (copy_to_user((void *)arg, &rt, sizeof(rt)) < 0)
      return -EFAULT;
    return 0;
  }
  if (req == RTC_SET_TIME) {
    if (!access_ok((void *)arg, sizeof(struct rtc_time_user)))
      return -EFAULT;
    struct rtc_time_user rt;
    if (copy_from_user(&rt, (void *)arg, sizeof(rt)) < 0)
      return -EFAULT;
    rtc_datetime_t dt = {
        .second = (uint8_t)rt.tm_sec,
        .minute = (uint8_t)rt.tm_min,
        .hour = (uint8_t)rt.tm_hour,
        .day = (uint8_t)rt.tm_mday,
        .month = (uint8_t)(rt.tm_mon + 1),
        .year = (uint16_t)(rt.tm_year + 1900),
        .century = (uint8_t)((rt.tm_year + 1900) / 100),
    };
    if (!rtc_set_datetime(&dt))
      return -EIO;
    return 0;
  }
  return -ENOTTY;
}

static vfs_ops_t dev_rtc_ops = {
    .ioctl = dev_rtc_ioctl,
};

// /dev/tty: nodo mágico, resuelve al ctty del proceso en cada operación.
static struct tty *dev_tty_resolve(void) {
  process_t *p = process_current();
  return p ? p->ctty : NULL;
}

static int64_t dev_tty_read(vfs_node_t *n, uint64_t off, size_t sz, void *buf) {
  (void)n;
  struct tty *t = dev_tty_resolve();
  if (!t)
    return -ENXIO;
  return tty_read(t, off, sz, buf);
}

static int64_t dev_tty_write(vfs_node_t *n, uint64_t off, size_t sz,
                             const void *buf) {
  (void)n;
  struct tty *t = dev_tty_resolve();
  if (!t)
    return -ENXIO;
  return tty_write(t, off, sz, buf);
}

// Con el fd: si es un pty hay que esperar a que el terminal lea (o EAGAIN).
static int64_t dev_tty_write_fd(file_descriptor_t *f, const void *ubuf, size_t n,
                                uint64_t *pos) {
  struct tty *t = dev_tty_resolve();
  if (!t)
    return -ENXIO;
  if (pos != &f->offset)
    return -ESPIPE;
  if (t->pty)
    return pty_slave_write_user((tty_pty_t *)t->pty, ubuf, n, f->flags & 04000);
  size_t total = 0;
  while (total < n) {
    uint8_t tmp[256];
    size_t c = n - total < sizeof(tmp) ? n - total : sizeof(tmp);
    if (copy_from_user(tmp, (const uint8_t *)ubuf + total, c) < 0)
      return total ? (int64_t)total : -EFAULT;
    tty_write(t, 0, c, tmp);
    total += c;
  }
  return (int64_t)total;
}

static int dev_tty_poll(vfs_node_t *n, short events) {
  (void)n;
  struct tty *t = dev_tty_resolve();
  if (!t)
    return 0;
  return tty_poll(t, events);
}

static int64_t dev_tty_ioctl(vfs_node_t *n, unsigned long req, uint64_t arg) {
  (void)n;
  struct tty *t = dev_tty_resolve();
  if (!t)
    return -ENOTTY;
  return tty_ioctl(t, req, arg);
}

static vfs_ops_t dev_tty_ops = {
    .read = dev_tty_read,
    .write = dev_tty_write,
    .write_fd = dev_tty_write_fd,
    .poll = dev_tty_poll,
    .ioctl = dev_tty_ioctl,
};

// /dev/hidinject: informes HID de boot de dispositivos que no son USB (Bluetooth).
// Cada write() = 'K' + 8 bytes (teclado) o 'M' + 3-4 bytes (raton).
static int64_t dev_hidinject_write(vfs_node_t *node, uint64_t offset,
                                   size_t size, const void *buf) {
  (void)node;
  (void)offset;
  const uint8_t *b = buf;
  if (size < 4 || size > 16 || (b[0] != 'K' && b[0] != 'M'))
    return -EINVAL;
  usb_hid_inject(b[0] == 'M', b + 1, (int)size - 1);
  return (int64_t)size;
}

static vfs_ops_t dev_hidinject_ops = {
    .read = dev_null_read,
    .write = dev_hidinject_write,
};

static const devfs_entry_t devfs_entries[] = {
    {"hidinject", &dev_hidinject_ops, VFS_CHARDEVICE, (10u << 8) | 206},
    {"fuse", &fuse_dev_ops, VFS_CHARDEVICE, (10u << 8) | 229},
    {"null", &dev_null_ops, VFS_CHARDEVICE, (1u << 8) | 3},
    {"zero", &dev_zero_ops, VFS_CHARDEVICE, (1u << 8) | 5},
    {"full", &dev_full_ops, VFS_CHARDEVICE, (1u << 8) | 7},
    {"kmsg", &dev_kmsg_ops, VFS_CHARDEVICE, (1u << 8) | 11},
    {"tty", &dev_tty_ops, VFS_CHARDEVICE, (5u << 8) | 0},
    {"rtc", &dev_rtc_ops, VFS_CHARDEVICE, (10u << 8) | 135},
    {"pts", &devfs_pts_dir_ops, VFS_DIRECTORY, 0},
    {"irq", &aur_irq_dir_ops, VFS_DIRECTORY, 0}, // <-- NUEVO
    {"urandom", &dev_urandom_ops, VFS_CHARDEVICE, (1u << 8) | 9},
    {"random", &dev_urandom_ops, VFS_CHARDEVICE, (1u << 8) | 8},
    {"dma", &dma_dev_ops, VFS_CHARDEVICE, (10u << 8) | 60},
    {"net0", &net_proxy_ops, VFS_CHARDEVICE, (10u << 8) | 200},
    {"blkproxy", &blkp_dev_ops, VFS_CHARDEVICE, (10u << 8) | 201},
    {"usbproxy", &uproxy_dev_ops, VFS_CHARDEVICE, (10u << 8) | 202},
    {"inputproxy", &inputp_dev_ops, VFS_CHARDEVICE, (10u << 8) | 203},
    {"msi", &msi_dev_ops, VFS_CHARDEVICE, (10u << 8) | 204},
    {"gpuproxy", &gpup_dev_ops, VFS_CHARDEVICE, (10u << 8) | 205},
};

// ===========================================================================
// [FIX] Ops de un block device del block layer. Se aplican a cualquier
// nodo devfs cuyo `priv` apunte a un `block_device_t`.
//
// Permite que fdisk, blkid, dd, mkdosfs abran /dev/<name> y lean/escriban
// sectores directamente. El VFS solo pasa la operación; el block layer
// hace el trabajo real (PIO, DMA, AHCI, ...).
//
// ioctls implementados: BLKGETSIZE, BLKGETSIZE64, BLKSSZGET. Los tres
// que usa busybox fdisk/blkid/partprobe. Sin ellos, fdisk cree que el
// disco tiene 0 sectores y rechaza operar.
// ===========================================================================

#define BLKGETSIZE 0x1260
#define BLKRRPART 0x125f
#define BLKSSZGET 0x1268
#define BLKGETSIZE64 0x80081272

// ===========================================================================
// [FIX] Block devices: reads/writes con offset/size arbitrarios.
//
// El block layer solo entiende de sectores completos y alineados. Los
// consumidores (blkid, fdisk, dd con bs distinto, hexdump) piden rangos
// de bytes arbitrarios. Sin este bounce buffer, pedir 4 bytes en el
// offset 82 (para leer la firma "FAT32   " de un BPB) fallaba con EINVAL,
// que es por lo que `blkid` no detectaba nada.
//
// La lógica: alinear el rango a [sector_ini, sector_fin], leer/escribir
// los sectores completos al bounce buffer, y copiar solo la parte que
// pide el usuario. Sin allocs en el camino caliente: un solo bounce de
// 4 KB en pila por llamada.
// ===========================================================================

// Tamaño del trozo con el que read/write/pread/pwrite pasan datos entre usuario
// y el nodo (buffer intermedio del kernel). Los FS con caché y E/S por extensión
// (ext2/ext4) y los discos en crudo piden trozos grandes: con 4 KiB cada lectura
// de 1 MiB eran 256 llamadas al FS (cada una con su cerrojo) y una anticipación
// minúscula.
static vfs_ops_t devfs_block_ops;
static inline size_t vfs_io_chunk(const vfs_node_t *n, size_t count) {
  size_t c = 4096;
  // Un mensaje no se trocea; si no cabe, el socket contesta EMSGSIZE.
  if (unix_node_is_msg(n))
    return count < 212993 ? count : 212993;
  if (n && n->ops && count > 4096) {
    if (n->ops == &devfs_block_ops)
      c = 512u * 1024u;
    else if (n->fs && n->fs->name && n->fs->name[0] == 'e' &&
             strcmp(n->fs->name, "ext2") == 0)
      c = 256u * 1024u;
    else if (n->fs && n->fs->name && strcmp(n->fs->name, "fuse") == 0)
      c = 128u * 1024u; // cada trozo es una ida y vuelta al demonio
  }
  return c < count ? c : count;
}

static int64_t devfs_block_read(vfs_node_t *node, uint64_t offset, size_t size,
                                void *buf) {
  block_device_t *bdev = (block_device_t *)node->priv;
  if (!bdev || !buf || size == 0)
    return 0;

  uint64_t total_bytes = bdev->num_sectors * (uint64_t)bdev->sector_size;
  if (offset >= total_bytes)
    return 0;
  if (offset + size > total_bytes)
    size = total_bytes - offset;
  if (size == 0)
    return 0;

  const uint32_t ssz = bdev->sector_size;
  const size_t MAX_SECTORS = 8; /* 4 KB con ssz=512 */
  uint8_t bounce[MAX_SECTORS * 512];

  size_t done = 0;
  uint8_t *out = (uint8_t *)buf;
  while (done < size) {
    uint64_t cur = offset + done;
    uint64_t first_lba = cur / ssz;
    uint32_t first_off = (uint32_t)(cur % ssz);

    size_t want = size - done;
    // Alineado y con sectores enteros de sobra: directo al buffer, en peticiones
    // de hasta 512 KiB (antes todo iba de 4 KiB en 4 KiB).
    if (first_off == 0 && want >= ssz) {
      uint32_t nfull = (uint32_t)(want / ssz);
      if (nfull > (512u * 1024u) / ssz)
        nfull = (512u * 1024u) / ssz;
      int rc = bdev_read(bdev, first_lba, nfull, out + done);
      if (rc != 0)
        return done > 0 ? (int64_t)done : rc;
      done += (size_t)nfull * ssz;
      continue;
    }
    uint32_t nsec = (uint32_t)((first_off + want + ssz - 1) / ssz);
    if (nsec > MAX_SECTORS)
      nsec = MAX_SECTORS;

    int rc = bdev_read(bdev, first_lba, nsec, bounce);
    if (rc != 0)
      return done > 0 ? (int64_t)done : rc;

    size_t avail = (size_t)nsec * ssz - first_off;
    size_t to_copy = (avail < want) ? avail : want;
    if (first_off + to_copy > (size_t)nsec * ssz)
      to_copy = (size_t)nsec * ssz - first_off;
    if (to_copy == 0)
      break;

    memcpy(out + done, bounce + first_off, to_copy);
    done += to_copy;
  }
  return (int64_t)done;
}

static int64_t devfs_block_write(vfs_node_t *node, uint64_t offset, size_t size,
                                 const void *buf) {
  block_device_t *bdev = (block_device_t *)node->priv;
  if (!bdev || !buf)
    return -EINVAL;
  if (bdev->is_read_only)
    return -EROFS;
  if (size == 0)
    return 0;

  uint64_t total_bytes = bdev->num_sectors * (uint64_t)bdev->sector_size;
  if (offset + size > total_bytes)
    return -ERANGE;

  const uint32_t ssz = bdev->sector_size;
  const size_t MAX_SECTORS = 8;
  uint8_t bounce[MAX_SECTORS * 512];

  size_t done = 0;
  const uint8_t *in = (const uint8_t *)buf;
  while (done < size) {
    uint64_t cur = offset + done;
    uint64_t first_lba = cur / ssz;
    uint32_t first_off = (uint32_t)(cur % ssz);

    size_t want = size - done;
    if (first_off == 0 && want >= ssz) { // directo, hasta 512 KiB por petición
      uint32_t nfull = (uint32_t)(want / ssz);
      if (nfull > (512u * 1024u) / ssz)
        nfull = (512u * 1024u) / ssz;
      int rc = bdev_write(bdev, first_lba, nfull, in + done);
      if (rc != 0)
        return done > 0 ? (int64_t)done : rc;
      done += (size_t)nfull * ssz;
      continue;
    }
    uint32_t nsec = (uint32_t)((first_off + want + ssz - 1) / ssz);
    if (nsec > MAX_SECTORS)
      nsec = MAX_SECTORS;

    size_t span = (size_t)nsec * ssz;

    // Si el rango cubre el sector completo Y está alineado, escribimos
    // directo (sin leer primero). Si no, hay que hacer read-modify-write.
    if (first_off == 0 && want >= span) {
      int rc = bdev_write(bdev, first_lba, nsec, in + done);
      if (rc != 0)
        return done > 0 ? (int64_t)done : rc;
      done += span;
      continue;
    }

    int rc = bdev_read(bdev, first_lba, nsec, bounce);
    if (rc != 0)
      return done > 0 ? (int64_t)done : rc;

    size_t avail = span - first_off;
    size_t to_copy = (avail < want) ? avail : want;
    memcpy(bounce + first_off, in + done, to_copy);

    rc = bdev_write(bdev, first_lba, nsec, bounce);
    if (rc != 0)
      return done > 0 ? (int64_t)done : rc;

    done += to_copy;
  }
  return (int64_t)done;
}

static int devfs_block_poll(vfs_node_t *node, short events) {
  (void)node;
  int rev = 0;
  if (events & 1) /*POLLIN*/
    rev |= 1;
  if (events & 4) /*POLLOUT*/
    rev |= 4;
  return rev;
}

static int64_t devfs_block_ioctl(vfs_node_t *node, unsigned long req,
                                 uint64_t arg) {
  block_device_t *bdev = (block_device_t *)node->priv;
  if (!bdev)
    return -ENOTTY;

  if (req == BLKGETSIZE) {
    uint32_t sz = (bdev->num_sectors > 0xFFFFFFFFULL)
                      ? 0xFFFFFFFFu
                      : (uint32_t)bdev->num_sectors;
    if (!access_ok((void *)arg, sizeof(sz)))
      return -EFAULT;
    if (copy_to_user((void *)arg, &sz, sizeof(sz)) < 0)
      return -EFAULT;
    return 0;
  }
  if (req == BLKGETSIZE64) {
    uint64_t sz = bdev->num_sectors * (uint64_t)bdev->sector_size;
    if (!access_ok((void *)arg, sizeof(sz)))
      return -EFAULT;
    if (copy_to_user((void *)arg, &sz, sizeof(sz)) < 0)
      return -EFAULT;
    return 0;
  }
  if (req == BLKRRPART) {
    // Relee la tabla de particiones (fdisk/aurora-install tras escribirla). Solo
    // sobre un disco entero; part_scan no vuelve a registrar lo ya escaneado.
    if (bdev->is_partition)
      return -EINVAL;
    part_rescan(bdev);
    return 0;
  }
  if (req == BLKSSZGET) {
    int32_t ssz = (int32_t)bdev->sector_size;
    if (!access_ok((void *)arg, sizeof(ssz)))
      return -EFAULT;
    if (copy_to_user((void *)arg, &ssz, sizeof(ssz)) < 0)
      return -EFAULT;
    return 0;
  }
  return -ENOTTY;
}

static vfs_ops_t devfs_block_ops = {
    .read = devfs_block_read,
    .write = devfs_block_write,
    .poll = devfs_block_poll,
    .ioctl = devfs_block_ioctl,
};

static int devfs_readdir(vfs_node_t *dir, uint64_t index, vfs_dirent_t *out) {
  if (!dir || !out)
    return -EINVAL;
  if (!(dir->flags & VFS_DIRECTORY))
    return -ENOTDIR;

  size_t n_entries = sizeof(devfs_entries) / sizeof(devfs_entries[0]);
  if (index < n_entries) {
    const char *name = devfs_entries[index].name;
    size_t len = strlen(name);
    if (len >= sizeof(out->name))
      len = sizeof(out->name) - 1;
    for (size_t i = 0; i < len; i++)
      out->name[i] = name[i];
    out->name[len] = '\0';
    out->type = devfs_entries[index].type;
    out->size = 0;
    return 0;
  }

  // [FIX] Tras los nodos estáticos, listar los block devices del block
  // layer. Como las particiones también se registran como devices
  // independientes (hda1, hda2, ...), aparecen aquí solas.
  int blk_idx = (int)(index - n_entries);
  int nblocks = blk_count();
  if (blk_idx < nblocks) {
    block_device_t *bdev = blk_get_by_index(blk_idx);
    if (bdev) {
      size_t len = strlen(bdev->name);
      if (len >= sizeof(out->name))
        len = sizeof(out->name) - 1;
      memcpy(out->name, bdev->name, len);
      out->name[len] = '\0';
      out->type = VFS_FILE;
      out->size = bdev->num_sectors * (uint64_t)bdev->sector_size;
      return 0;
    }
  }

  // Nodos dinamicos (devtmpfs): dri/, input/, mknod...
  return devtmpfs_readdir("", (uint64_t)(blk_idx - nblocks), out);
}

// vfs_lookup() reescribe node->name con el path completo ("/dev/dri"); el
// registro dinamico trabaja con rutas relativas a /dev ("dri", "" = raiz).
static const char *devfs_dir_rel(const vfs_node_t *dir) {
  const char *p = dir->name;
  if (strncmp(p, "/dev", 4) == 0 && (p[4] == 0 || p[4] == '/'))
    p += 4;
  while (*p == '/')
    p++;
  return p;
}

// Subdirectorios dinamicos de /dev (dri/, input/, ...).
static int devfs_sub_readdir(vfs_node_t *dir, uint64_t index,
                             vfs_dirent_t *out) {
  if (!dir || !out)
    return -EINVAL;
  return devtmpfs_readdir(devfs_dir_rel(dir), index, out);
}

// Busca el ops de un char device conocido por (major<<8|minor): tabla
// estatica de devfs y despues el registro dinamico.
static bool devfs_find_rdev(uint32_t rdev, vfs_ops_t **ops, void **priv) {
  size_t n = sizeof(devfs_entries) / sizeof(devfs_entries[0]);
  for (size_t i = 0; i < n; i++) {
    if (devfs_entries[i].rdev == rdev &&
        (devfs_entries[i].type & VFS_CHARDEVICE)) {
      *ops = devfs_entries[i].ops;
      *priv = NULL;
      return true;
    }
  }
  return devtmpfs_find_by_rdev(rdev, ops, priv);
}

static bool devfs_name_taken(const char *rel) {
  size_t n = sizeof(devfs_entries) / sizeof(devfs_entries[0]);
  for (size_t i = 0; i < n; i++)
    if (strcmp(rel, devfs_entries[i].name) == 0)
      return true;
  if (blk_lookup(rel))
    return true;
  return devtmpfs_exists(rel);
}

// rel = ruta dentro de /dev del hijo `name` de `dir`.
static int devfs_child_path(vfs_node_t *dir, const char *name, char *rel,
                            size_t rel_sz) {
  size_t nl = strlen(name);
  const char *base = devfs_dir_rel(dir);
  size_t bl = strlen(base);
  if (nl == 0 || bl + nl + 2 > rel_sz)
    return -ENAMETOOLONG;
  if (bl) {
    memcpy(rel, base, bl);
    rel[bl] = '/';
    memcpy(rel + bl + 1, name, nl + 1);
  } else {
    memcpy(rel, name, nl + 1);
  }
  return 0;
}

static int devfs_mknod(vfs_node_t *dir, const char *name, uint32_t mode,
                       uint32_t rdev) {
  char rel[64];
  int rc = devfs_child_path(dir, name, rel, sizeof(rel));
  if (rc < 0)
    return rc;
  if (devfs_name_taken(rel))
    return -EEXIST;
  vfs_ops_t *ops = NULL;
  void *priv = NULL;
  if (!devfs_find_rdev(rdev, &ops, &priv))
    return -ENODEV; // ningun driver registrado con ese major:minor
  return devtmpfs_register(rel, rdev, mode, 0, 0, ops, priv);
}

static int devfs_unlink(vfs_node_t *dir, const char *name) {
  char rel[64];
  int rc = devfs_child_path(dir, name, rel, sizeof(rel));
  if (rc < 0)
    return rc;
  rc = devtmpfs_unregister(rel);
  if (rc == -ENOENT && devfs_name_taken(rel))
    return -EPERM; // nodo estatico o block device
  return rc;
}

static vfs_ops_t devfs_dir_ops = {
    .readdir = devfs_readdir,
    .mknod = devfs_mknod,
    .unlink = devfs_unlink,
};

static vfs_ops_t devfs_sub_dir_ops = {
    .readdir = devfs_sub_readdir,
    .mknod = devfs_mknod,
    .unlink = devfs_unlink,
};

static vfs_node_t *devfs_lookup(void *fs_priv, const char *path) {
  (void)fs_priv;
  if (!path || path[0] != '/')
    return NULL;

  if (path[1] == '\0') {
    vfs_node_t *n = kzalloc(sizeof(vfs_node_t));
    if (!n)
      return NULL;
    n->name[0] = '/';
    n->name[1] = '\0';
    n->flags = VFS_DIRECTORY;
    n->ops = &devfs_dir_ops;
    n->mode = S_IFDIR | 0755;
    n->uid = 0;
    n->gid = 0;
    return n;
  }

  const char *name = path + 1;

  // /dev/fd, /dev/fd/N, /dev/std{in,out,err}: enlaces a /proc/self/fd como en
  // Linux. Sin ellos bash no podia hacer sustitucion de procesos (<(...)) y
  // lsblk fallaba con "/dev/fd/63: No such file or directory".
  {
    const char *tgt = NULL;
    char tb[48];
    if (strcmp(name, "fd") == 0)
      tgt = "/proc/self/fd";
    else if (strcmp(name, "stdin") == 0)
      tgt = "/proc/self/fd/0";
    else if (strcmp(name, "stdout") == 0)
      tgt = "/proc/self/fd/1";
    else if (strcmp(name, "stderr") == 0)
      tgt = "/proc/self/fd/2";
    else if (strncmp(name, "fd/", 3) == 0 && name[3] >= '0' && name[3] <= '9' &&
             strlen(name) < 16) {
      snprintf(tb, sizeof(tb), "/proc/self/fd/%s", name + 3);
      tgt = tb;
    }
    if (tgt) {
      vfs_node_t *n = kzalloc(sizeof(vfs_node_t));
      if (!n)
        return NULL;
      size_t nl = strlen(name);
      if (nl >= sizeof(n->name))
        nl = sizeof(n->name) - 1;
      memcpy(n->name, name, nl);
      n->name[nl] = '\0';
      n->flags = VFS_FILE;
      n->is_symlink = 1;
      size_t tl = strlen(tgt);
      memcpy(n->link_target, tgt, tl + 1);
      n->mode = S_IFLNK | 0777;
      return n;
    }
  }

  // /pts/N
  if (strncmp(name, "pts/", 4) == 0) {
    const char *num = name + 4;
    if (*num == '\0')
      return NULL;
    int idx = 0;
    while (*num >= '0' && *num <= '9') {
      idx = idx * 10 + (*num - '0');
      if (idx >= PTY_MAX)
        return NULL;
      num++;
    }
    if (*num != '\0')
      return NULL;
    if (!pty_is_in_use(idx))
      return NULL;

    vfs_node_t *n = kzalloc(sizeof(vfs_node_t));
    if (!n)
      return NULL;
    size_t nl = strlen(name);
    if (nl >= sizeof(n->name))
      nl = sizeof(n->name) - 1;
    memcpy(n->name, name, nl);
    n->name[nl] = '\0';
    n->flags = VFS_CHARDEVICE;
    n->ops = NULL;
    n->mode = S_IFCHR | 0620;
    n->uid = 0;
    n->gid = 5;
    n->rdev = (136u << 8) | (uint32_t)idx;
    return n;
  }

  // /irq/N — solo decimal (legacy + MSI). El .aur pide "0x62" como "98".
  if (strncmp(name, "irq/", 4) == 0) {
    const char *num = name + 4;
    if (*num == '\0')
      return NULL;
    uint32_t irq = 0;
    while (*num >= '0' && *num <= '9') {
      irq = irq * 10 + (uint32_t)(*num - '0');
      if (irq >= IRQ_USER_MAX)
        return NULL;
      num++;
    }
    if (*num != '\0')
      return NULL;

    struct aur_irq_ctx *ctx = aur_irq_get_ctx_pub(irq);
    if (!ctx)
      return NULL;

    vfs_node_t *n = kzalloc(sizeof(vfs_node_t));
    if (!n)
      return NULL;
    size_t nl = strlen(name);
    if (nl >= sizeof(n->name))
      nl = sizeof(n->name) - 1;
    memcpy(n->name, name, nl);
    n->name[nl] = '\0';
    n->flags = VFS_CHARDEVICE;
    n->ops = &aur_irq_node_ops;
    n->priv = ctx;
    n->mode = S_IFCHR | 0660;
    n->uid = 0;
    n->gid = 0;
    n->rdev = (10u << 8) | 200;
    return n;
  }

  // Nodos registrados dinamicamente (dri/card0, input/event0, mknod...),
  // incluidos los directorios implicitos.
  {
    vfs_node_t *dn = devtmpfs_lookup(name, &devfs_sub_dir_ops);
    if (dn)
      return dn;
  }

  // Rechazar subpaths no soportados.
  for (const char *p = name; *p; p++) {
    if (*p == '/')
      return NULL;
  }

  // [FIX] ¿Es un block device del block layer?
  block_device_t *bdev = blk_lookup(name);
  if (bdev) {
    vfs_node_t *n = kzalloc(sizeof(vfs_node_t));
    if (!n)
      return NULL;
    size_t nlen = strlen(name);
    if (nlen >= sizeof(n->name))
      nlen = sizeof(n->name) - 1;
    memcpy(n->name, name, nlen);
    n->name[nlen] = '\0';
    n->flags = VFS_FILE; // VFS no tiene bit block device; el modo sí
    n->ops = &devfs_block_ops;
    n->priv = bdev;
    n->size = bdev->num_sectors * (uint64_t)bdev->sector_size;
    n->mode = S_IFBLK | (bdev->is_read_only ? 0444 : 0660);
    n->uid = 0;
    n->gid = 6; // "disk"
    // [FIX] rdev único por disco: major=8, minor=índice.
    int idx = -1;
    int nb = blk_count();
    for (int i = 0; i < nb; i++) {
      if (blk_get_by_index(i) == bdev) {
        idx = i;
        break;
      }
    }
    n->rdev = (8u << 8) | (uint32_t)(idx < 0 ? 0 : idx);
    return n;
  }

  // Nodos estáticos.
  size_t n_entries = sizeof(devfs_entries) / sizeof(devfs_entries[0]);
  for (size_t i = 0; i < n_entries; i++) {
    if (strcmp(name, devfs_entries[i].name) == 0) {
      vfs_node_t *n = kzalloc(sizeof(vfs_node_t));
      if (!n)
        return NULL;
      size_t nlen = strlen(name);
      if (nlen >= sizeof(n->name))
        nlen = sizeof(n->name) - 1;
      memcpy(n->name, name, nlen);
      n->name[nlen] = '\0';
      n->flags = devfs_entries[i].type;
      n->ops = devfs_entries[i].ops;
      if (devfs_entries[i].type & VFS_DIRECTORY) {
        n->mode = S_IFDIR | 0755;
      } else {
        n->mode = S_IFCHR | 0666;
      }
      n->uid = 0;
      n->gid = 0;
      n->rdev = devfs_entries[i].rdev;

      // [dmesg] /dev/kmsg usa offset como índice de registro, no como
      // byte-count.
      if (strcmp(name, "kmsg") == 0)
        n->offset_is_index = 1;

      return n;
    }
  }
  return NULL;
}

static int devfs_statfs(void *fs_priv, struct vfs_statfs *out) {
  (void)fs_priv;
  memset(out, 0, sizeof(*out));
  out->f_type = 0x01021994;
  out->f_bsize = 4096;
  out->f_frsize = 4096;
  out->f_namelen = 255;
  return 0;
}

static vfs_fs_ops_t devfs_fs_ops = {
    .lookup = devfs_lookup,
    .statfs = devfs_statfs,
    .name = "devfs",
};

// [3.3.c] Itera la mount table. El callback recibe cada mount.
void vfs_for_each_mount(vfs_mount_iter_cb_t cb, void *arg) {
  if (!cb)
    return;
  unsigned long flags = spin_lock_irqsave(&g_mounts_lock);
  for (struct vfs_mount *m = NS_MOUNTS; m; m = m->next) {
    const char *name = (m->ops && m->ops->name) ? m->ops->name : "unknown";
    struct vfs_mount_desc d;
    memset(&d, 0, sizeof(d));
    if (m->ops == fuse_get_vfs_ops()) {
      fuse_describe(m->fs_priv, &d);
      if (d.type[0])
        name = d.type;
    }
    if (cb(m->path, name, m->is_bind, m->bind_source, arg,
           d.source[0] ? &d : NULL) != 0)
      break;
  }
  spin_unlock_irqrestore(&g_mounts_lock, flags);
}

// ===========================================================================
// Init
// ===========================================================================
void vfs_init(void) {
  memset(&stdin_node, 0, sizeof(stdin_node));
  strcpy(stdin_node.name, "/dev/console");
  stdin_node.flags = VFS_CHARDEVICE;
  stdin_node.ops = &console_ops;
  stdin_node.mode = S_IFCHR | 0666;
  stdin_node.uid = 0;
  stdin_node.gid = 0;

  memset(&stdout_node, 0, sizeof(stdout_node));
  strcpy(stdout_node.name, "/dev/console");
  stdout_node.flags = VFS_CHARDEVICE;
  stdout_node.ops = &console_ops;
  stdout_node.mode = S_IFCHR | 0666;
  stdout_node.uid = 0;
  stdout_node.gid = 0;

  memset(&stderr_node, 0, sizeof(stderr_node));
  strcpy(stderr_node.name, "/dev/console");
  stderr_node.flags = VFS_CHARDEVICE;
  stderr_node.ops = &console_ops;
  stderr_node.mode = S_IFCHR | 0666;
  stderr_node.uid = 0;
  stderr_node.gid = 0;

  spin_init(&g_mounts_lock);
  g_init_ns.mounts = NULL;

  int rc = vfs_mount("/", tarfs_get_vfs_ops(), NULL);
  if (rc != 0) {
    LOG_ERR("[VFS] fallo al montar tarfs en /: %d", rc);
  } else {
    LOG_INFO("[VFS] VFS inicializado (tarfs en /)");
  }
  int rc2 = vfs_mount("/dev", &devfs_fs_ops, NULL);
  if (rc2 != 0) {
    LOG_ERR("[VFS] fallo al montar devfs en /dev: %d", rc2);
  } else {
    LOG_INFO("[VFS] devfs montado en /dev");
  }
  aur_irq_init(); // <-- NUEVO
  blkp_init();
  gpup_init();
  uproxy_init();
  int rc3 = vfs_mount("/proc", procfs_get_vfs_ops(), NULL);
  if (rc3 != 0) {
    LOG_ERR("[VFS] fallo al montar procfs en /proc: %d", rc3);
  } else {
    LOG_INFO("[VFS] procfs montado en /proc");
  }
  extern struct vfs_fs_ops *sysfs_get_vfs_ops(void);
  extern void sysfs_init(void);
  sysfs_init();
  int rc4 = vfs_mount("/sys", sysfs_get_vfs_ops(), NULL);
  if (rc4 != 0) {
    LOG_ERR("[VFS] fallo al montar sysfs en /sys: %d", rc4);
  } else {
    LOG_INFO("[VFS] sysfs montado en /sys");
  }
  // ---------------------------------------------------------------------------
  // [tmpfs] /etc, /tmp, /var, /run. Toda la logica (mount + prepoblado
  // de /etc, lectura de ld.so.cache desde tarfs) vive en tmpfs_init().
  // ---------------------------------------------------------------------------
  tmpfs_init();
  evdev_publish_udev();
  drm_udev_publish();
}

// ===========================================================================
// Helpers internos de FDs
// ===========================================================================
static void fd_init_wqs(file_descriptor_t *fd) {
  mutex_init(&fd->lock);
  mutex_init(&fd->rd_lock);
  wait_queue_init(&fd->read_wq);
  wait_queue_init(&fd->write_wq);
  fd->flock_mode = 0; // [flock]
  fd->owner = 0;      // [LinuxKPI L4] F_SETOWN
  fd->ep_refs = 0;
}

// fd de kernel (fuera de la tabla de ningun proceso) sobre un nodo, con ref
// propia al nodo. Sirve de respaldo de VMAs; soltar con vfs_fd_put_ref.
file_descriptor_t *vfs_kernel_fd_new(vfs_node_t *node, int flags) {
  if (!node)
    return NULL;
  file_descriptor_t *fd = (file_descriptor_t *)kmalloc(sizeof(file_descriptor_t));
  if (!fd)
    return NULL;
  vfs_node_ref(node);
  fd->node = node;
  fd->offset = 0;
  fd->flags = flags;
  fd->ref_count = 1;
  fd_init_wqs(fd);
  return fd;
}

file_descriptor_t *vfs_create_stdio_fd(int stdio_type) {
  file_descriptor_t *fd =
      (file_descriptor_t *)kmalloc(sizeof(file_descriptor_t));
  if (!fd)
    return NULL;
  fd->offset = 0;
  fd->ref_count = 1;
  fd_init_wqs(fd);

  if (stdio_type == 0) {
    fd->node = &stdin_node;
    fd->flags = O_RDONLY;
  } else if (stdio_type == 1) {
    fd->node = &stdout_node;
    fd->flags = O_WRONLY;
  } else {
    fd->node = &stderr_node;
    fd->flags = O_WRONLY;
  }
  return fd;
}

// ===========================================================================
// FDs por proceso
// ===========================================================================
static void fd_put(file_descriptor_t *f);
static int vfs_open_impl(void *proc_ptr, const char *path, int flags,
                         int nofollow) {
  process_t *proc = (process_t *)proc_ptr;
  if (!proc || !path)
    return -EINVAL;

  // El fd definitivo se elige al final, bajo fd_lock (vfs_fd_install_ref):
  // elegirlo aqui sin cerrojo hacia que dos hilos abriendo a la vez
  // recibieran el mismo numero y uno pisara al otro (Chromium: "FD
  // ownership violation").

  // /dev/ptmx y /dev/pts/N crean recursos frescos en cada open. La
  // firma de ops->open no permite pasar contexto por-open, así que
  // interceptamos aquí.
  int free_fd = -1;
  if (strcmp(path, "/dev/pts/ptmx") == 0)
    path = "/dev/ptmx"; // devpts montado aparte (sandbox)
  if (strcmp(path, "/dev/ptmx") == 0 || strncmp(path, "/dev/pts/", 9) == 0) {
    for (int i = 0; i < MAX_PROCESS_FDS; i++) {
      if (!proc->fds[i]) {
        free_fd = i;
        break;
      }
    }
    if (free_fd == -1)
      return -EMFILE;
  }
  if (strcmp(path, "/dev/ptmx") == 0) {
    int rc = pty_open_master_fd(proc, free_fd);
    if (rc == 0) // O_NONBLOCK del propio open (antes se perdía)
      proc->fds[free_fd]->flags = flags & (3 | 04000 | 020000);
    return rc == 0 ? free_fd : rc;
  }
  if (strncmp(path, "/dev/pts/", 9) == 0) {
    const char *p = path + 9;
    if (*p < '0' || *p > '9')
      return -ENOENT;
    int idx = 0;
    while (*p >= '0' && *p <= '9') {
      idx = idx * 10 + (*p - '0');
      if (idx > 1000)
        return -ENOENT;
      p++;
    }
    if (*p != '\0')
      return -ENOENT;
    int rc = pty_open_slave_fd(proc, free_fd, idx);
    if (rc == 0)
      proc->fds[free_fd]->flags = flags & (3 | 04000 | 020000);
    if (rc == 0 && !(flags & 0400)) // sin O_NOCTTY: puede pasar a ser su terminal de control
      pty_acquire_ctty(proc, idx);
    return rc == 0 ? free_fd : rc;
  }

  vfs_node_t *node = nofollow ? vfs_lookup_nofollow(path) : vfs_lookup(path);
  if (!node) {
    LOG_TRACE("[VFS-OPEN-FAIL] lookup('%s')=NULL", path);
    return -ENOENT;
  }
  return vfs_open_node_for_proc(proc, node, flags, 0);
}

int vfs_open_node_for_proc(void *proc_ptr, vfs_node_t *node, int flags,
                           int created) {
  process_t *proc = (process_t *)proc_ptr;
  int rc = 0;
  uint32_t mflags = node->mflags;
  int wr = flags & (O_WRONLY | O_RDWR);
  if ((wr || (flags & 0x200 /*O_TRUNC*/)) && (mflags & VFS_MS_RDONLY))
    rc = -EROFS;
  else if ((mflags & VFS_MS_NODEV) &&
           ((node->flags & VFS_CHARDEVICE) || (node->mode & S_IFMT) == S_IFCHR ||
            (node->mode & S_IFMT) == S_IFBLK)) // mount -o nodev
    rc = -EACCES;
  else if (!created) // [3.4.d] permiso segun los flags de apertura
    rc = vfs_check_access(node, wr || (flags & 0x200) ? VFS_W_OK : VFS_R_OK);
  flags &= ~0x200; // truncar lo hace quien llama
  if (mflags & VFS_MS_SYNCHRONOUS)
    flags |= VFS_O_SYNC;
  if (rc == 0 && node->ops && node->ops->open)
    rc = node->ops->open(node, flags);
  if (rc != 0) {
    vfs_node_free(node);
    return rc;
  }

  file_descriptor_t *f = (file_descriptor_t *)kmalloc(sizeof(*f));
  if (!f) {
    vfs_node_free(node);
    return -ENOMEM;
  }
  f->node = node;
  f->offset = 0;
  f->flags = flags;
  f->ref_count = 1;
  fd_init_wqs(f);
  rc = vfs_fd_install_ref(proc, f, 0);
  if (rc < 0)
    fd_put(f);
  return rc;
}

int vfs_open_for_proc(void *proc_ptr, const char *path, int flags) {
  return vfs_open_impl(proc_ptr, path, flags, 0);
}

// open(O_PATH|O_NOFOLLOW) sobre un symlink: el fd referencia el propio enlace.
int vfs_open_nofollow_for_proc(void *proc_ptr, const char *path, int flags) {
  return vfs_open_impl(proc_ptr, path, flags, 1);
}

void posix_lock_release_ofd(void *desc);
void posix_lock_release_file(uint32_t pid, void *fs, uint64_t ino);

static file_descriptor_t *fd_get_for_proc(process_t *proc, int fd) {
  if (!proc || fd < 0 || fd >= MAX_PROCESS_FDS)
    return NULL;
  // Proceso de un solo hilo: nadie mas cambia su tabla.
  if (proc->team_size == 1 && proc == process_current()) {
    file_descriptor_t *f = proc->fds[fd];
    if (f)
      __atomic_fetch_add(&f->ref_count, 1, __ATOMIC_ACQUIRE);
    return f;
  }
  mutex_lock(&proc->fd_lock);
  file_descriptor_t *f = proc->fds[fd];
  if (f)
    __atomic_fetch_add(&f->ref_count, 1, __ATOMIC_ACQUIRE);
  mutex_unlock(&proc->fd_lock);
  return f;
}

bool epoll_file_put(file_descriptor_t *f); // epoll.c

static void fd_put(file_descriptor_t *f) {
  if (!f)
    return;
  if (__atomic_load_n(&f->ep_refs, __ATOMIC_ACQUIRE) && epoll_file_put(f))
    return;
  int new_rc = __atomic_sub_fetch(&f->ref_count, 1, __ATOMIC_ACQ_REL);
  if (new_rc == 0) {
    posix_lock_release_ofd(f); // [fcntl OFD locks]
    vfs_node_free(f->node);
    kfree(f);
  }
}

int vfs_close_for_proc(void *proc_ptr, int fd) {
  process_t *proc = (process_t *)proc_ptr;
  // close() de un fd invalido es EBADF (antes -1 = EPERM, que no es lo que
  // Linux devuelve y que glibc/Wine no esperan).
  if (!proc || fd < 0 || fd >= MAX_PROCESS_FDS)
    return -EBADF;

  mutex_lock(&proc->fd_lock);
  file_descriptor_t *f = proc->fds[fd];
  if (!f) {
    mutex_unlock(&proc->fd_lock);
    return -EBADF;
  }
  proc->fds[fd] = NULL;
  // Un fd cerrado no conserva FD_CLOEXEC: el numero lo reutiliza el siguiente
  // open/pipe/socket y heredaba el bit (apt marca fds 3..40 como cloexec y
  // luego crea el pipe de --status-fd en uno de ellos: dpkg no lo recibia).
  fd_cloexec_clr(proc, fd);
  mutex_unlock(&proc->fd_lock);

  // [fcntl POSIX locks] cerrar cualquier fd suelta los locks del proceso.
  if (f->node)
    // Misma clave que k_fcntl_lock (vfs_node_sb): con n->fs el cierre nunca
    // encontraba el lock en ext2 y apt dejaba /var/lib/dpkg/lock tomado.
    posix_lock_release_file(proc->pid, (void *)vfs_node_sb(f->node),
                            f->node->inode);
  int rc = f->node ? fuse_flush_node(f->node) : 0;
  fd_put(f);
  return rc;
}

int vfs_fd_is_msg(void *proc_ptr, int fd) {
  file_descriptor_t *f = fd_get_for_proc((process_t *)proc_ptr, fd);
  if (!f)
    return 0;
  int r = unix_node_is_msg(f->node)                            ? VFS_MSG_SOCKET
          : f->node && f->node->ops == &fuse_dev_ops ? VFS_MSG_FUSE
                                                     : 0;
  fd_put(f);
  return r;
}

int64_t vfs_msg_io(void *proc_ptr, int fd, void *kbuf, size_t n, int write) {
  file_descriptor_t *f = fd_get_for_proc((process_t *)proc_ptr, fd);
  if (!f)
    return -EBADF;
  int64_t r = -EINVAL;
  if (f->node && f->node->ops == &fuse_dev_ops) {
    if (write)
      r = fuse_dev_reply(f->node, kbuf, n);
  } else if (unix_node_is_msg(f->node)) {
    r = write ? f->node->ops->write(f->node, 0, n, kbuf)
              : f->node->ops->read(f->node, 0, n, kbuf);
  }
  fd_put(f);
  return r;
}

// Helpers para pasar file_descriptor_t entre procesos (SCM_RIGHTS).
file_descriptor_t *vfs_fd_get_ref(void *proc_ptr, int fd) {
  return fd_get_for_proc((process_t *)proc_ptr, fd);
}

void vfs_fd_put_ref(file_descriptor_t *f) { fd_put(f); }

// Instala `f` (consumiendo la referencia del llamante) en el primer fd libre.
int vfs_fd_install_ref(void *proc_ptr, file_descriptor_t *f, int cloexec) {
  process_t *proc = (process_t *)proc_ptr;
  if (!proc || !f)
    return -EBADF;
  mutex_lock(&proc->fd_lock);
  for (int i = 0; i < MAX_PROCESS_FDS; i++) {
    if (!proc->fds[i]) {
      proc->fds[i] = f;
      if (cloexec)
        fd_cloexec_set(proc, i);
      else
        fd_cloexec_clr(proc, i);
      mutex_unlock(&proc->fd_lock);
      return i;
    }
  }
  mutex_unlock(&proc->fd_lock);
  return -EMFILE;
}

// El cerrojo del fd protege la posicion, que solo importa en ficheros. En lo que
// puede hacer esperar (tiene poll), las lecturas llevan el suyo: con uno solo,
// un hilo dormido en read() impedia a otro escribir en el mismo socket o
// eventfd, y quien iba a contestar no recibia nada: los dos parados para siempre.
#define VFS_SMALL_IO 256
static inline void vfs_buf_free(uint8_t *k, const uint8_t *small) {
  if (k != small)
    kfree(k);
}

static mutex_t *fd_read_lock(file_descriptor_t *f) {
  vfs_node_t *n = f->node;
  int stream = n && n->ops && n->ops->poll && n->ops != &devfs_block_ops &&
               !memfd_is_node(n);
  return stream ? &f->rd_lock : &f->lock;
}

int vfs_fd_would_block(void *proc_ptr, int fd) {
  file_descriptor_t *f = fd_get_for_proc((process_t *)proc_ptr, fd);
  if (!f)
    return 0;
  int stream = fd_read_lock(f) == &f->rd_lock;
  int r = stream && !(f->node->ops->poll(f->node, 1 /* POLLIN */) & (1 | 8 | 16));
  fd_put(f);
  return r;
}

// 1 si f es un fichero de disco o memoria (sus lecturas y escrituras no esperan
// a nadie y su FS ya se protege solo).
static int fd_plain_file(const file_descriptor_t *f) {
  const vfs_node_t *n = f->node;
  if (!n || !(n->flags & VFS_FILE) || !n->fs || !n->fs->name)
    return 0;
  const char *fn = n->fs->name;
  return !strcmp(fn, "ext2") || !strcmp(fn, "tmpfs") || !strcmp(fn, "tarfs");
}
// Error de leer (o escribir) por un fd cuyo nodo no sabe hacerlo.
static int fd_no_op(const file_descriptor_t *f, int write) {
  if (vfs_node_is_pipe(f->node))
    return -EBADF;
  if (f->node && (f->node->flags & VFS_DIRECTORY))
    return write ? -EBADF : -EISDIR;
  return write ? -EBADF : -EINVAL;
}

int64_t vfs_read_for_proc(void *proc_ptr, int fd, void *buf, size_t count) {
  process_t *proc = (process_t *)proc_ptr;
  if (!proc || (!buf && count))
    return -EFAULT;
  if (count == 0)
    return 0;

  file_descriptor_t *f = fd_get_for_proc(proc, fd);
  if (!f)
    return -EBADF;
  // Las tuberias y los sockets tienen sus propios cerrojos y no los retienen
  // mientras duermen.
  if ((vfs_node_is_pipe(f->node) && f->node->ops->read_fd) ||
      unix_node_is(f->node) || inet_node_is(f->node)) {
    int64_t r = f->node->ops->read_fd(f, buf, count, &f->offset);
    fd_put(f);
    return r;
  }
  mutex_t *rl = fd_read_lock(f);
  // [LinuxKPI L4] read con el fd: buffer de usuario y offset por puntero.
  if (f->node && f->node->ops && f->node->ops->read_fd) {
    mutex_lock(rl);
    int64_t r = f->node->ops->read_fd(f, buf, count, &f->offset);
    mutex_unlock(rl);
    fd_put(f);
    return r;
  }
  if ((f->flags & 3) == O_WRONLY && fd_plain_file(f)) {
    fd_put(f);
    return -EBADF;
  }
  if (!f->node || !f->node->ops || !f->node->ops->read) {
    int rc = fd_no_op(f, 0);
    fd_put(f);
    return rc;
  }

  // O_NONBLOCK (fcntl F_SETFL): la mayoria de ops->read bloquean. Si el nodo
  // sabe decir si hay datos (poll), un fd no bloqueante sin datos da EAGAIN en
  // vez de dormir (pty master de foot, tty, pipes...). POLLERR/POLLHUP si dejan
  // pasar: el read devuelve el error o EOF.
  if ((f->flags & 0x800 /* O_NONBLOCK */) && f->node->ops->poll) {
    int rev = f->node->ops->poll(f->node, 1 /* POLLIN */);
    if (!(rev & (1 | 0x8 | 0x10))) {
      fd_put(f);
      return -EAGAIN;
    }
  }

  mutex_lock(rl);
  const size_t chunk_size = vfs_io_chunk(f->node, count);
  uint8_t small[VFS_SMALL_IO]; // lo pequeño, sin pasar por el heap
  uint8_t *kbuf =
      count <= sizeof(small) ? small : (uint8_t *)kmalloc_dirty(chunk_size);
  if (!kbuf) {
    mutex_unlock(rl);
    fd_put(f);
    return -ENOMEM;
  }

  size_t total = 0;
  while (total < count) {
    size_t chunk = count - total;
    if (chunk > chunk_size)
      chunk = chunk_size;

    int64_t bytes = f->node->ops->read(f->node, f->offset, chunk, kbuf);
    if (bytes < 0) {
      if (total == 0) {
        vfs_buf_free(kbuf, small);
        mutex_unlock(rl);
        fd_put(f);
        return bytes;
      }
      break;
    }
    if (bytes == 0)
      break;
    if ((uint64_t)bytes > chunk) {
      vfs_buf_free(kbuf, small);
      mutex_unlock(rl);
      fd_put(f);
      return total > 0 ? (int64_t)total : -EIO;
    }

    if (copy_to_user((uint8_t *)buf + total, kbuf, (size_t)bytes) < 0) {
      if (total == 0) {
        vfs_buf_free(kbuf, small);
        mutex_unlock(rl);
        fd_put(f);
        return -EFAULT;
      }
      break;
    }

    if (f->node->offset_is_index)
      f->offset += 1; // el offset es índice de registro
    else
      f->offset += (uint64_t)bytes; // el offset es byte-count

    total += (size_t)bytes;
    if ((size_t)bytes < chunk)
      break;
  }

  vfs_buf_free(kbuf, small);
  mutex_unlock(rl);
  fd_put(f);
  return (int64_t)total;
}

static int64_t vfs_write_file(file_descriptor_t *f, const void *buf, size_t count);
// Perfil (/proc/aurora-prof): write() por tipo de destino y tamaño.
// 0 otro, 1 pipe, 2 dispositivo de caracteres, 3 ext2, 4 tmpfs, 5 fat32,
// 6 con write_fd (sockets, evdev...); +8 si count >= 64 KiB.
uint64_t g_prof_wr_cyc[16], g_prof_wr_cnt[16], g_prof_wr_bytes[16];
struct prof_wc { char comm[16]; uint64_t cnt, cyc; } g_prof_wc[32];

// Entrada de g_prof_wc para el nombre de `p` (quien escribe tanto). Se recuerda en
// el proceso: solo se busca la primera vez y si cambia de nombre.
static struct prof_wc *prof_wc_of(process_t *p) {
  const char *cm = p->comm[0] ? p->comm : "?";
  int c = p->prof_wc - 1;
  if (c >= 0 && strncmp(g_prof_wc[c].comm, cm, 15) == 0)
    return &g_prof_wc[c];
  for (int i = 0; i < 32; i++) {
    char exp = 0;
    if (__atomic_compare_exchange_n(&g_prof_wc[i].comm[0], &exp, cm[0], 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      for (int j = 1; j < 15 && cm[j]; j++)
        g_prof_wc[i].comm[j] = cm[j];
    if (strncmp(g_prof_wc[i].comm, cm, 15) == 0) {
      p->prof_wc = (uint8_t)(i + 1);
      return &g_prof_wc[i];
    }
  }
  return NULL;
}

int64_t vfs_write_for_proc(void *proc_ptr, int fd, const void *buf,
                           size_t count) {
  int k = 0;
  process_t *pp = (process_t *)proc_ptr;
  if (!pp || !buf)
    return -1;
  file_descriptor_t *f = fd_get_for_proc(pp, fd);
  if (!f)
    return count ? -1 : 0;
  // En un socket, escribir 0 bytes puede ser un datagrama vacio.
  if (count == 0 && !unix_node_is(f->node) && !inet_node_is(f->node)) {
    fd_put(f);
    return 0;
  }
  {
    vfs_node_t *n = f->node;
    if (n && vfs_node_is_pipe(n))
      k = 1;
    else if (n && n->ops && n->ops->write_fd)
      k = 6;
    else if (n && n->fs && n->fs->name && n->fs->name[0] == 'e')
      k = 3;
    else if (n && n->fs && n->fs->name && n->fs->name[0] == 't' &&
             n->fs->name[1] == 'm')
      k = 4;
    else if (n && n->fs && n->fs->name && n->fs->name[0] == 'f')
      k = 5;
    else if (n && (n->flags & VFS_CHARDEVICE))
      k = 2;
  }
  if (count >= 65536)
    k += 8;
  uint64_t t0 = __builtin_ia32_rdtsc();
  int64_t r = vfs_write_file(f, buf, count);
  uint64_t cyc = __builtin_ia32_rdtsc() - t0;
  __atomic_fetch_add(&g_prof_wr_cyc[k], cyc, __ATOMIC_RELAXED);
  struct prof_wc *wc = prof_wc_of(pp);
  if (wc) {
    __atomic_fetch_add(&wc->cnt, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&wc->cyc, cyc, __ATOMIC_RELAXED);
  }
  __atomic_fetch_add(&g_prof_wr_cnt[k], 1, __ATOMIC_RELAXED);
  if (r > 0)
    __atomic_fetch_add(&g_prof_wr_bytes[k], (uint64_t)r, __ATOMIC_RELAXED);
  return r;
}

// Escribe en `f` y suelta la referencia que trae.
static int64_t vfs_write_file(file_descriptor_t *f, const void *buf,
                              size_t count) {
  if ((vfs_node_is_pipe(f->node) && f->node->ops->write_fd) ||
      unix_node_is(f->node) || inet_node_is(f->node)) {
    int64_t r = f->node->ops->write_fd(f, buf, count, &f->offset);
    fd_put(f);
    return r;
  }
  if (f->node && f->node->ops && f->node->ops->write_fd) { // [LinuxKPI L4]
    mutex_lock(&f->lock);
    int64_t r = f->node->ops->write_fd(f, buf, count, &f->offset);
    mutex_unlock(&f->lock);
    fd_put(f);
    return r;
  }
  if ((f->flags & 3) == O_RDONLY && fd_plain_file(f)) {
    fd_put(f);
    return -EBADF;
  }
  if (!f->node || !f->node->ops || !f->node->ops->write) {
    int rc = fd_no_op(f, 1);
    fd_put(f);
    return rc;
  }

  mutex_lock(&f->lock);
  const size_t chunk_size = vfs_io_chunk(f->node, count);
  uint8_t small[VFS_SMALL_IO]; // lo pequeño, sin pasar por el heap
  uint8_t *kbuf =
      count <= sizeof(small) ? small : (uint8_t *)kmalloc_dirty(chunk_size);
  if (!kbuf) {
    mutex_unlock(&f->lock);
    fd_put(f);
    return -ENOMEM;
  }

  size_t total = 0;
  while (total < count) {
    size_t chunk = count - total;
    if (chunk > chunk_size)
      chunk = chunk_size;

    if (copy_from_user(kbuf, (const uint8_t *)buf + total, chunk) < 0) {
      if (total == 0) {
        vfs_buf_free(kbuf, small);
        mutex_unlock(&f->lock);
        fd_put(f);
        return -EFAULT;
      }
      break;
    }

    // O_APPEND: dos fds sobre el mismo fichero deben añadir al final real,
    // no a su copia del tamaño. ext2 acepta (uint64_t)-1 como "al final".
    // ext2 y tmpfs aceptan (uint64_t)-1 como "al final" (bajo su cerrojo).
    int append_ext2 = (f->flags & VFS_O_APPEND) && f->node->fs && f->node->fs->name &&
                      (strcmp(f->node->fs->name, "ext2") == 0 ||
                       strcmp(f->node->fs->name, "tmpfs") == 0);
    // El resto (tmpfs, FAT...): al final según el tamaño de ahora, no el que
    // había al abrir (dos procesos añadiendo al mismo log se pisaban).
    if ((f->flags & VFS_O_APPEND) && !append_ext2 && (f->node->flags & VFS_FILE))
      f->offset = f->node->size;
    // O_NONBLOCK en un pipe lleno: EAGAIN en vez de dormir. Solo pipes: otros
    // nodos (tty...) no siempre saben contestar POLLOUT en su poll.
    int64_t bytes = f->node->ops->write(
        f->node, append_ext2 ? (uint64_t)-1 : f->offset, chunk, kbuf);
    if (bytes < 0) {
      if (total == 0) {
        vfs_buf_free(kbuf, small);
        mutex_unlock(&f->lock);
        fd_put(f);
        return bytes;
      }
      break;
    }
    if ((uint64_t)bytes > chunk) {
      vfs_buf_free(kbuf, small);
      mutex_unlock(&f->lock);
      fd_put(f);
      return total > 0 ? (int64_t)total : -EIO;
    }

    f->offset = append_ext2 ? (uint64_t)f->node->size : f->offset + (uint64_t)bytes;
    total += (size_t)bytes;
    if ((size_t)bytes < chunk)
      break;
  }

  vfs_buf_free(kbuf, small);
  if (total > 0 && (f->flags & VFS_O_SYNC) && f->node && f->node->ops &&
      f->node->ops->fsync)
    f->node->ops->fsync(f->node); // O_SYNC / mount -o sync
  mutex_unlock(&f->lock);
  fd_put(f);
  return (int64_t)total;
}

// ---------------------------------------------------------------------------
// [glibc] pread64 / pwrite64: como read/write pero con offset explícito,
// sin tocar f->offset. glibc los usa para leer cabeceras ELF de .so
// antes de mmap'earlas.
// ---------------------------------------------------------------------------
int64_t vfs_pread_for_proc(void *proc_ptr, int fd, void *buf, size_t count,
                           uint64_t offset) {
  process_t *proc = (process_t *)proc_ptr;
  if (!proc || (!buf && count))
    return -EFAULT;
  if (count == 0)
    return 0;

  file_descriptor_t *f = fd_get_for_proc(proc, fd);
  if (!f)
    return -EBADF;
  if (f->node && ((f->node->mode & 0170000) == 0010000 ||
                  (f->node->mode & 0170000) == 0140000)) {
    fd_put(f);
    return -ESPIPE;
  }
  if (f->node && f->node->ops && f->node->ops->read_fd) { // [LinuxKPI L4]
    uint64_t pos = offset;
    int64_t r = f->node->ops->read_fd(f, buf, count, &pos);
    fd_put(f);
    return r;
  }
  if ((f->flags & 3) == O_WRONLY && fd_plain_file(f)) {
    fd_put(f);
    return -EBADF;
  }
  if (!f->node || !f->node->ops || !f->node->ops->read) {
    int rc = fd_no_op(f, 0);
    fd_put(f);
    return rc;
  }

  // pread no usa la posicion: en estos FS, que ya se protegen solos, varios
  // hilos leen a la vez por el mismo fd.
  mutex_t *lk = fd_plain_file(f) ? NULL : &f->lock;
  if (lk)
    mutex_lock(lk);
  const size_t chunk_size = vfs_io_chunk(f->node, count);
  uint8_t small[VFS_SMALL_IO];
  uint8_t *kbuf =
      count <= sizeof(small) ? small : (uint8_t *)kmalloc_dirty(chunk_size);
  if (!kbuf) {
    if (lk)
      mutex_unlock(lk);
    fd_put(f);
    return -ENOMEM;
  }

  size_t total = 0;
  while (total < count) {
    size_t chunk = count - total;
    if (chunk > chunk_size)
      chunk = chunk_size;

    int64_t bytes = f->node->ops->read(f->node, offset + total, chunk, kbuf);
    if (bytes < 0) {
      if (total == 0) {
        vfs_buf_free(kbuf, small);
        if (lk)
      mutex_unlock(lk);
        fd_put(f);
        return bytes;
      }
      break;
    }
    if (bytes == 0)
      break;
    if ((uint64_t)bytes > chunk) {
      vfs_buf_free(kbuf, small);
      if (lk)
      mutex_unlock(lk);
      fd_put(f);
      return total > 0 ? (int64_t)total : -EIO;
    }

    if (copy_to_user((uint8_t *)buf + total, kbuf, (size_t)bytes) < 0) {
      if (total == 0) {
        vfs_buf_free(kbuf, small);
        if (lk)
      mutex_unlock(lk);
        fd_put(f);
        return -EFAULT;
      }
      break;
    }

    total += (size_t)bytes;
    if ((size_t)bytes < chunk)
      break;
  }

  vfs_buf_free(kbuf, small);
  if (lk)
      mutex_unlock(lk);
  fd_put(f);
  return (int64_t)total;
}

int64_t vfs_pwrite_for_proc(void *proc_ptr, int fd, const void *buf,
                            size_t count, uint64_t offset) {
  process_t *proc = (process_t *)proc_ptr;
  if (!proc || (!buf && count))
    return -EFAULT;
  if (count == 0)
    return 0;

  file_descriptor_t *f = fd_get_for_proc(proc, fd);
  if (!f)
    return -EBADF;
  if (f->node && ((f->node->mode & 0170000) == 0010000 ||
                  (f->node->mode & 0170000) == 0140000)) {
    fd_put(f);
    return -ESPIPE;
  }
  if (f->node && f->node->ops && f->node->ops->write_fd) { // [LinuxKPI L4]
    uint64_t pos = offset;
    int64_t r = f->node->ops->write_fd(f, buf, count, &pos);
    fd_put(f);
    return r;
  }
  if ((f->flags & 3) == O_RDONLY && fd_plain_file(f)) {
    fd_put(f);
    return -EBADF;
  }
  if (!f->node || !f->node->ops || !f->node->ops->write) {
    int rc = fd_no_op(f, 1);
    fd_put(f);
    return rc;
  }

  mutex_lock(&f->lock);
  const size_t chunk_size = vfs_io_chunk(f->node, count);
  uint8_t small[VFS_SMALL_IO];
  uint8_t *kbuf =
      count <= sizeof(small) ? small : (uint8_t *)kmalloc_dirty(chunk_size);
  if (!kbuf) {
    mutex_unlock(&f->lock);
    fd_put(f);
    return -ENOMEM;
  }

  size_t total = 0;
  while (total < count) {
    size_t chunk = count - total;
    if (chunk > chunk_size)
      chunk = chunk_size;

    if (copy_from_user(kbuf, (const uint8_t *)buf + total, chunk) < 0) {
      if (total == 0) {
        vfs_buf_free(kbuf, small);
        mutex_unlock(&f->lock);
        fd_put(f);
        return -EFAULT;
      }
      break;
    }

    int64_t bytes = f->node->ops->write(f->node, offset + total, chunk, kbuf);
    if (bytes < 0) {
      if (total == 0) {
        vfs_buf_free(kbuf, small);
        mutex_unlock(&f->lock);
        fd_put(f);
        return bytes;
      }
      break;
    }
    if ((uint64_t)bytes > chunk) {
      vfs_buf_free(kbuf, small);
      mutex_unlock(&f->lock);
      fd_put(f);
      return total > 0 ? (int64_t)total : -EIO;
    }

    total += (size_t)bytes;
    if ((size_t)bytes < chunk)
      break;
  }

  vfs_buf_free(kbuf, small);
  if (total > 0 && (f->flags & VFS_O_SYNC) && f->node && f->node->ops &&
      f->node->ops->fsync)
    f->node->ops->fsync(f->node); // O_SYNC / mount -o sync
  mutex_unlock(&f->lock);
  fd_put(f);
  return (int64_t)total;
}

int64_t vfs_seek_for_proc(void *proc_ptr, int fd, int64_t offset, int whence) {
  process_t *proc = (process_t *)proc_ptr;
  if (!proc)
    return -EINVAL;

  file_descriptor_t *f = fd_get_for_proc(proc, fd);
  if (!f)
    return -EBADF;
  // Tuberias y sockets no se pueden posicionar: ESPIPE. dpkg/tar/cat lo usan para
  // saltar relleno con lseek(SEEK_CUR) y, si "funciona", se saltan sin leer y el
  // flujo se desincroniza (dpkg se caia al desempaquetar).
  if (f->node && ((f->node->mode & 0170000) == 0010000 ||
                  (f->node->mode & 0170000) == 0140000)) {
    fd_put(f);
    return -ESPIPE;
  }
  if (f->node && f->node->ops && f->node->ops->llseek) { // [LinuxKPI L4]
    mutex_lock(&f->lock);
    int64_t r = f->node->ops->llseek(f, offset, whence, f->offset);
    if (r >= 0)
      f->offset = (uint64_t)r;
    mutex_unlock(&f->lock);
    fd_put(f);
    return r;
  }
  mutex_lock(&f->lock);
  if (!f->node) {
    mutex_unlock(&f->lock);
    fd_put(f);
    return -EINVAL;
  }

  uint64_t new_off = f->offset;
  if (whence == SEEK_SET) {
    if (offset < 0) {
      mutex_unlock(&f->lock);
      fd_put(f);
      return -EINVAL;
    }
    new_off = (uint64_t)offset;
  } else if (whence == SEEK_CUR) {
    if (offset < 0 && (uint64_t)(-offset) > f->offset) {
      mutex_unlock(&f->lock);
      fd_put(f);
      return -EINVAL;
    }
    new_off = f->offset + offset;
  } else if (whence == SEEK_END) {
    ext2_refresh_node(f->node);
    tmpfs_refresh_node(f->node); // el final real, no el de cuando se abrió
    // [dmesg] Para /dev/kmsg (offset_is_index), END = fin del ring.
    if (f->node->offset_is_index) {
      extern uint64_t klog_line_count(void);
      extern uint64_t klog_lines_gone(void);
      new_off = klog_lines_gone() + klog_line_count();
      if (offset < 0 && (uint64_t)(-offset) > new_off) {
        mutex_unlock(&f->lock);
        fd_put(f);
        return -EINVAL;
      }
      new_off += offset;
    } else {
      if (offset < 0 && (uint64_t)(-offset) > f->node->size) {
        mutex_unlock(&f->lock);
        fd_put(f);
        return -EINVAL;
      }
      new_off = f->node->size + offset;
    }
  } else if (whence == 3 /* SEEK_DATA */) {
    // [dmesg] Linux trata SEEK_DATA como SEEK_SET en /dev/kmsg:
    // vuelve al principio del ring. dmesg lo usa para posicionarse
    // antes de leer el log completo. NO saltar al final.
    if (!f->node->offset_is_index) {
      // Ficheros normales: sin huecos, todo es dato (como ext4 sin extents
      // dispersos). cp/tar/rsync lo usan para detectar ficheros dispersos.
      if (offset < 0) {
        mutex_unlock(&f->lock);
        fd_put(f);
        return -EINVAL;
      }
      if ((uint64_t)offset >= f->node->size) {
        mutex_unlock(&f->lock);
        fd_put(f);
        return -ENXIO;
      }
      new_off = (uint64_t)offset;
      f->offset = new_off;
      mutex_unlock(&f->lock);
      fd_put(f);
      return (int64_t)new_off;
    }
    extern uint64_t klog_lines_gone(void);
    new_off = klog_lines_gone();
  } else if (whence == 4 /* SEEK_HOLE */ && !f->node->offset_is_index) {
    // El unico "hueco" es el que hay justo en EOF.
    if (offset < 0) {
      mutex_unlock(&f->lock);
      fd_put(f);
      return -EINVAL;
    }
    if ((uint64_t)offset >= f->node->size) {
      mutex_unlock(&f->lock);
      fd_put(f);
      return -ENXIO;
    }
    new_off = f->node->size;
  } else {
    mutex_unlock(&f->lock);
    fd_put(f);
    return -EINVAL;
  }
  f->offset = new_off;
  mutex_unlock(&f->lock);
  fd_put(f);
  return (int64_t)new_off;
}

int vfs_fstat_for_proc(void *proc_ptr, int fd, vfs_stat_t *st) {
  process_t *proc = (process_t *)proc_ptr;
  if (!proc || !st)
    return -EFAULT;
  file_descriptor_t *f = fd_get_for_proc(proc, fd);
  if (!f)
    return -EBADF;
  vfs_node_t *n = f->node;
  if (!n) {
    fd_put(f);
    return -EBADF;
  }
  // El nodo es una copia de cuando se abrio: lo que haya cambiado por otro fd o
  // por su ruta (tamaño, enlaces, permisos) se trae del inodo.
  tmpfs_refresh_node(n);
  ext2_refresh_node(n);
  fuse_refresh_node(n);
  *st = (vfs_stat_t){
      .flags = n->flags,
      .size = n->size,
      .inode = n->inode,
      .mtime_sec = n->mtime_sec,
      .mode = n->mode,
      .uid = n->uid,
      .gid = n->gid,
      .rdev = n->rdev,
      .nlink = n->nlink,
      .atime_sec = n->atime_sec,
      .ctime_sec = n->ctime_sec,
      .blocks = n->blocks,
  };
  fd_put(f);
  return 0;
}

// ===========================================================================
// Wait queues por fd
// ===========================================================================
static bool fd_node_readable(void *arg) {
  file_descriptor_t *f = (file_descriptor_t *)arg;
  if (!f || !f->node)
    return true;
  if (!f->node->ops || !f->node->ops->readable)
    return true;
  return f->node->ops->readable(f->node);
}

int vfs_wait_readable(void *proc_ptr, int fd) {
  process_t *proc = (process_t *)proc_ptr;
  if (!proc || fd < 0 || fd >= MAX_PROCESS_FDS || !proc->fds[fd])
    return -1;

  file_descriptor_t *f = proc->fds[fd];
  if (!f->node || !f->node->ops || !f->node->ops->readable)
    return 0;

  return wait_event_interruptible(&f->read_wq, fd_node_readable, f);
}

void vfs_notify_readable(file_descriptor_t *fd) {
  if (!fd)
    return;
  wake_up_all(&fd->read_wq);
}

void vfs_notify_writable(file_descriptor_t *fd) {
  if (!fd)
    return;
  wake_up_all(&fd->write_wq);
}

int vfs_node_poll(vfs_node_t *node, short events) {
  if (!node)
    return 0;
  if (node->ops && node->ops->poll) {
    // Como Linux: solo los eventos pedidos, mas POLLERR, POLLHUP y POLLNVAL.
    int mask = (int)(unsigned short)events | 0x8 | 0x10 | 0x20;
    if (events & 0x40) // POLLRDNORM
      mask |= 1;
    if (events & 0x100) // POLLWRNORM
      mask |= 4;
    return node->ops->poll(node, events) & mask;
  }
  int r = 0;
  if (events & 1)
    r |= 1;
  if (events & 4)
    r |= 4;
  return r;
}

int64_t vfs_node_ioctl(vfs_node_t *node, unsigned long req, uint64_t arg) {
  if (!node || !node->ops || !node->ops->ioctl)
    return -ENOTTY;
  return node->ops->ioctl(node, req, arg);
}
// [LinuxKPI L4] kill_fasync: SIGIO (o la señal pedida) al dueño de F_SETOWN
// (pid > 0 o grupo < 0). Contexto de tarea (toma cerrojos de procesos).
int vfs_send_sigio(int owner, int sig) {
  if (sig <= 0 || sig > 63)
    return -EINVAL;
  if (owner > 0)
    return process_kill((uint32_t)owner, sig);
  if (owner < 0) {
    int n = process_signal_pgrp((uint32_t)(-owner), 1ULL << sig);
    return n < 0 ? n : 0;
  }
  return 0;
}

int vfs_fd_owner(file_descriptor_t *f) {
  return f ? __atomic_load_n(&f->owner, __ATOMIC_RELAXED) : 0;
}

// ---------------------------------------------------------------------------
// [LinuxKPI L4] Nodos y fds para la capa (struct file de Linux = nodo VFS).
// ---------------------------------------------------------------------------
vfs_node_t *vfs_node_alloc(const char *name, uint32_t vflags, uint32_t mode,
                           uint32_t rdev, vfs_ops_t *ops, void *priv,
                           uint64_t size) {
  vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(*n));
  if (!n)
    return NULL;
  strncpy(n->name, name ? name : "anon", sizeof(n->name) - 1);
  n->flags = vflags;
  n->mode = mode;
  n->rdev = rdev;
  n->ops = ops;
  n->priv = priv;
  n->size = size;
  n->ref_count = 1;
  return n;
}

void *vfs_node_get_priv(vfs_node_t *n) { return n ? n->priv : NULL; }
vfs_ops_t *vfs_node_ops(vfs_node_t *n) { return n ? n->ops : NULL; }
void vfs_node_set_priv(vfs_node_t *n, void *priv) {
  if (n)
    n->priv = priv;
}
vfs_node_t *vfs_fd_node(file_descriptor_t *f) { return f ? f->node : NULL; }
int vfs_fd_flags(file_descriptor_t *f) { return f ? f->flags : 0; }

// Hueco reservado (get_unused_fd_flags): un fd que no hace nada hasta que
// vfs_fd_install_node lo sustituye. Si el usuario lo cierra antes, se va.
static vfs_ops_t reserved_ops;
static vfs_node_t reserved_node = {.name = "reserved", .ops = &reserved_ops,
                                   .ref_count = 1 << 30};

static int fd_is_reserved(file_descriptor_t *f) {
  return f && f->node == &reserved_node;
}

int vfs_fd_reserve(int cloexec) {
  process_t *proc = process_current();
  if (!proc)
    return -EBADF;
  file_descriptor_t *f = (file_descriptor_t *)kzalloc(sizeof(*f));
  if (!f)
    return -ENOMEM;
  f->node = &reserved_node;
  f->ref_count = 1;
  fd_init_wqs(f);
  __atomic_fetch_add(&reserved_node.ref_count, 1, __ATOMIC_RELAXED);
  int fd = vfs_fd_install_ref(proc, f, cloexec);
  if (fd < 0) {
    __atomic_fetch_sub(&reserved_node.ref_count, 1, __ATOMIC_RELAXED);
    kfree(f);
  }
  return fd;
}

// Sustituye el hueco `fd` por un fd nuevo sobre `node` (consume la referencia
// del llamante al nodo). -EBADF si el hueco ya no esta (el usuario lo cerro).
int vfs_fd_install_node(int fd, vfs_node_t *node, int flags) {
  process_t *proc = process_current();
  if (!proc || fd < 0 || fd >= MAX_PROCESS_FDS || !node)
    return -EBADF;
  file_descriptor_t *nf = (file_descriptor_t *)kzalloc(sizeof(*nf));
  if (!nf)
    return -ENOMEM;
  nf->node = node;
  nf->flags = flags & ~0x80000; // O_CLOEXEC va en el bitmap del proceso
  nf->ref_count = 1;
  fd_init_wqs(nf);
  mutex_lock(&proc->fd_lock);
  file_descriptor_t *old = proc->fds[fd];
  if (!fd_is_reserved(old)) {
    mutex_unlock(&proc->fd_lock);
    kfree(nf);
    return -EBADF;
  }
  proc->fds[fd] = nf;
  mutex_unlock(&proc->fd_lock);
  fd_put(old);
  return 0;
}

void vfs_fd_unreserve(int fd) {
  process_t *proc = process_current();
  if (!proc || fd < 0 || fd >= MAX_PROCESS_FDS)
    return;
  mutex_lock(&proc->fd_lock);
  file_descriptor_t *old = proc->fds[fd];
  if (!fd_is_reserved(old)) {
    mutex_unlock(&proc->fd_lock);
    return;
  }
  proc->fds[fd] = NULL;
  mutex_unlock(&proc->fd_lock);
  fd_put(old);
}

// [LinuxKPI L7] vm_mmap/vm_munmap de los drivers: mapea un nodo del VFS en el
// proceso actual sin que el usuario tenga un fd (GEM_MMAP legacy de i915).
// Un fd temporal lleva el nodo a sys_mmap; el VMA conserva sus propias
// referencias, asi que el fd se cierra al volver. Devuelve la direccion o
// -errno.
int64_t vfs_mmap_node_current(vfs_node_t *node, uint64_t addr, uint64_t len,
                              uint64_t prot, uint64_t flags, uint64_t off) {
  process_t *proc = process_current();
  if (!proc || !node)
    return -EINVAL;
  int fd = vfs_fd_reserve(1);
  if (fd < 0)
    return fd;
  vfs_node_ref(node);
  int rc = vfs_fd_install_node(fd, node, 0);
  if (rc) {
    vfs_node_free(node);
    vfs_fd_unreserve(fd);
    return rc;
  }
  int64_t r = sys_mmap(proc, addr, len, prot, flags, fd, off);
  vfs_close_for_proc(proc, fd);
  return r;
}

int64_t vfs_munmap_current(uint64_t addr, uint64_t len) {
  process_t *proc = process_current();
  return proc ? sys_munmap(proc, addr, len) : -EINVAL;
}

file_descriptor_t *vfs_fd_get_current(int fd) {
  return fd_get_for_proc(process_current(), fd);
}

// Ver vfs.h. ext2_sb_of/fat32_sb_of devuelven NULL si el nodo no es suyo.
extern const void *ext2_sb_of(const vfs_node_t *n);
extern const void *fat32_sb_of(const vfs_node_t *n);
const void *vfs_node_sb(const vfs_node_t *n) {
  if (!n || !n->fs)
    return NULL;
  const void *sb = ext2_sb_of(n);
  if (!sb)
    sb = fat32_sb_of(n);
  return sb ? sb : (const void *)n->fs;
}
