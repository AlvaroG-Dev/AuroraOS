// kernel/vfs.h
#ifndef VFS_H
#define VFS_H

#include "mutex.h"
#include "wait.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Bits independientes. Un nodo tiene EXACTAMENTE uno de estos.
// VFS_CHARDEVICE era 0x03 (== FILE|DIRECTORY), lo que hacía que
// `flags & VFS_DIRECTORY` diera true en un chardevice y rompía
// vfs_readdir/vfs_truncate. Ahora es un bit propio.
#define VFS_FILE 0x01
#define VFS_DIRECTORY 0x02
#define VFS_CHARDEVICE 0x04
#define VFS_SYMLINK_ENT 0x08 // solo en vfs_dirent_t.type (getdents -> DT_LNK)
// Solo en vfs_dirent_t.type (getdents -> DT_FIFO/DT_SOCK/DT_BLK), como ext2.
#define VFS_FIFO_ENT 0x10
#define VFS_SOCK_ENT 0x20
#define VFS_BLK_ENT 0x40

// Bit interno de fd->flags: cada write() se vuelca (O_SYNC/O_DSYNC o mount -o sync).
#define VFS_O_SYNC 0x40000000
#define VFS_O_APPEND 0x20000000 // fd con O_APPEND: write() añade al final
#define O_RDONLY 0x0000
#define O_WRONLY 0x0001
#define O_RDWR 0x0002
#define O_CREAT 0x0040

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

// ---------------------------------------------------------------------------
// [3.4.a] Bits POSIX de modo. Mismos valores que Linux x86_64.
// El tipo (S_IFDIR/S_IFREG/S_IFCHR) va en mode; la abstracción rápida
// de Aurora sigue en flags (VFS_FILE/VFS_DIRECTORY/VFS_CHARDEVICE).
// ---------------------------------------------------------------------------
#define S_IFMT 0170000
#define S_IFSOCK 0140000
#define S_IFLNK 0120000
#define S_IFREG 0100000
#define S_IFBLK 0060000
#define S_IFDIR 0040000
#define S_IFCHR 0020000
#define S_IFIFO 0010000

#define S_ISUID 04000
#define S_ISGID 02000
#define S_ISVTX 01000
#define S_IRWXU 00700
#define S_IRWXG 00070
#define S_IRWXO 00007

// [3.4.d] Bits de acceso para access(2) y vfs_check_access.
// Coinciden con Linux x86_64.
#define VFS_F_OK 0
#define VFS_X_OK 1
#define VFS_W_OK 2
#define VFS_R_OK 4

#define MAX_PROCESS_FDS 1024 // make -jN y ld necesitan > 256 (Plan_GCC K5)

// Longitud máxima de un path normalizado (coincide con name[] de vfs_node).
#define VFS_PATH_MAX 512

// Longitud máxima de UN componente (NAME_MAX de Linux = 255 + NUL). ext2 admite
// nombres de 255 bytes; vfs_dirent_t.name y los nombres de tmpfs usan esto.
#define VFS_NAME_MAX 256

typedef struct vfs_node vfs_node_t;
typedef struct vfs_fs_ops vfs_fs_ops_t;
struct process;   // [FASE 4.3] forward-decl para vfs_ops.mmap
struct file_descriptor; // [LinuxKPI L4] vfs_ops.*_fd
struct vma;             // [LinuxKPI L4] vfs_ops.mmap_dev

// ---------------------------------------------------------------------------
// [4.1] statfs: información del FS montado en un path.
// ---------------------------------------------------------------------------
struct vfs_statfs {
  uint64_t f_type;    // magic del FS
  uint64_t f_bsize;   // optimal transfer block size
  uint64_t f_blocks;  // total de bloques
  uint64_t f_bfree;   // bloques libres
  uint64_t f_bavail;  // bloques libres para no-privilegiados
  uint64_t f_files;   // inodos totales
  uint64_t f_ffree;   // inodos libres
  uint64_t f_namelen; // longitud máx de nombre
  uint64_t f_frsize;  // fragment size
  uint64_t f_flags;   // ST_RDONLY/ST_NOSUID/... (los rellena vfs_statfs)
  uint64_t f_fsid;    // id del FS (los rellena vfs_statfs)
};

// ---------------------------------------------------------------------------
// vfs_stat: metadatos de un nodo. mtime_sec en epoch UNIX (0 = sin
// soporte, p.ej. tarfs/devfs/procfs).
// ---------------------------------------------------------------------------
typedef struct vfs_stat {
  uint32_t flags;
  size_t size;
  uint32_t inode;
  int64_t mtime_sec;
  // [3.4.a] Copia directa de node->mode/uid/gid. VFS genérico.
  uint32_t mode;
  uint32_t uid;
  uint32_t gid;
  uint32_t rdev; // [4.4] Nuevo
  // [ext2 E0.1] 0 = el FS no lo sabe: syscall.c usa el valor de siempre
  // (nlink 1/2, atime=ctime=mtime, blocks = size/512).
  uint32_t nlink;
  int64_t atime_sec;
  int64_t ctime_sec;
  uint64_t blocks; // en unidades de 512 bytes
} vfs_stat_t;

typedef struct vfs_dirent {
  char name[VFS_NAME_MAX];
  uint32_t type; // VFS_FILE o VFS_DIRECTORY
  uint64_t size;
} vfs_dirent_t;

// ---------------------------------------------------------------------------
// Ops a nivel de nodo. Cada FS define las suyas. Semántica:
//   read/write: mismo contrato que read(2)/write(2). Devuelven bytes
//     transferidos, 0 en EOF, o negativo en error.
//   open: valida el acceso según flags. Devuelve 0 si OK.
//   close: libera recursos del nodo al cerrar el último fd. Puede ser NULL.
//   readable: para wait_readable. Puede ser NULL (siempre legible).
// ---------------------------------------------------------------------------
typedef struct vfs_ops {
  int64_t (*read)(vfs_node_t *node, uint64_t offset, size_t size, void *buf);
  int64_t (*write)(vfs_node_t *node, uint64_t offset, size_t size,
                   const void *buf);
  int (*open)(vfs_node_t *node, int flags);
  int (*close)(vfs_node_t *node);
  bool (*readable)(vfs_node_t *node);

  int (*create)(vfs_node_t *dir, const char *name, uint32_t mode);
  int (*mkdir)(vfs_node_t *dir, const char *name, uint32_t mode);
  int (*unlink)(vfs_node_t *dir, const char *name);
  // mknod(2) de un char device: crea `name` en `dir` con permisos `mode` y
  // numero de dispositivo `rdev` ((major<<8)|minor). NULL => -EPERM.
  int (*mknod)(vfs_node_t *dir, const char *name, uint32_t mode,
               uint32_t rdev);

  int (*truncate)(vfs_node_t *node, uint64_t new_size);

  int (*readdir)(vfs_node_t *dir, uint64_t index, vfs_dirent_t *out);
  int (*rename)(vfs_node_t *src_dir, const char *src_name, vfs_node_t *dst_dir,
                const char *dst_name);

  // [3.1] Lee el target de un symlink. Devuelve la longitud copiada
  // (sin NUL) o negativo. Si NULL, el VFS usa node->link_target.
  int (*readlink)(vfs_node_t *node, char *buf, size_t bufsize);

  // [3.1] Crea un symlink `name` -> `target` en el directorio `dir`.
  // Solo FS RW lo implementan. tarfs (RO) lo deja NULL.
  int (*symlink)(vfs_node_t *dir, const char *name, const char *target);

  // NUEVOS:
  // Devuelve una máscara con POLLIN (1), POLLOUT (4), POLLERR (8), etc.
  // Si NULL, el VFS asume (POLLIN|POLLOUT) siempre listo (ficheros regulares).
  int (*poll)(vfs_node_t *node, short events);

  // [PTY fix] Wait queue sobre la que dormir cuando poll() no está listo.
  // Si NULL, el VFS usa la wq del file_descriptor_t (comportamiento
  // antiguo). Los PTYs devuelven &pty->m_read_wq del master (o el
  // read_wq del slave tty) para que pty_slave_emit() despierte al
  // poller directamente.
  wait_queue_t *(*poll_wq)(vfs_node_t *node);

  // req es el request de ioctl; arg es un puntero de USERLAND sin validar.
  // El handler de ioctl debe hacer access_ok/copy_to_user.
  // Si NULL, devuelve -ENOTTY.
  int64_t (*ioctl)(vfs_node_t *node, unsigned long req, uint64_t arg);

  // [4.2] Cambia mtime del nodo. `mtime_sec` en epoch (0 = no soportado).
  // Si NULL, vfs_utimes() devuelve 0 (no-op silencioso como Linux en FS
  // sin timestamps).
  int (*utimes)(vfs_node_t *node, int64_t mtime_sec);

  // [3.4.c] Cambia el modo del nodo. Solo el dueño o root pueden
  // llamar; el VFS ya lo comprueba. FS sin soporte dejan NULL.
  int (*chmod)(vfs_node_t *node, uint32_t mode);

  // [3.4.c] Cambia owner/group. uid/gid = (uint32_t)-1 → no cambiar
  // ese campo. Solo root puede llamar. FS sin soporte dejan NULL.
  int (*chown)(vfs_node_t *node, uint32_t uid, uint32_t gid);

  // [3.2] Crea un hard link `name` → `target` en `dir`. Solo FS con
  // soporte real (ext2, tmpfs) lo implementan. tarfs (RO) deja NULL
  // → EROFS. FAT32 no puede → EPERM.
  int (*link)(vfs_node_t *dir, const char *name, vfs_node_t *target);

  // [FIX-PERF] Sincroniza los datos sucios de este nodo al medio.
  // Solo FS con caché en RAM lo implementan. NULL → no-op.
  int (*fsync)(vfs_node_t *node);

  // [FASE 4.3] mmap de un nodo especial (resourceN de sysfs,
  // /dev/mem, DMA buffers, etc.).
  //
  // sys_mmap() llama a este callback si el fd corresponde a un nodo
  // con ops->mmap != NULL, ANTES de mapear. El VFS ya creó el VMA
  // del proceso (tipo VMA_MMIO); este callback debe:
  //   1. Chequear las capabilities del proceso (`proc->aur.caps`).
  //      Para MMIO: `AUR_CAP_MMIO`. El callback decide qué cap pedir.
  //   2. Chequear rangos (offset + length <= tamaño del recurso).
  //   3. Mapear las PTEs con paging_map_page_in, marcándolas con
  //      PTE_NOCACHE (MMIO no debe cachearse) y PTE_SPECIAL (para
  //      que paging_free_user_space no las devuelva al PMM).
  //   4. Devolver 0 si OK, -errno en error (sys_mmap hará rollback
  //      del VMA con vma_unmap_range).
  //
  // Los nodos con ops->mmap NO necesitan ops->read.
  int (*mmap)(vfs_node_t *node, struct process *proc, uint64_t vaddr,
              uint64_t length, uint64_t prot, uint64_t flags,
              uint64_t offset);
  // mmap(MAP_SHARED) por demand paging: devuelve la pagina fisica `pgoff` del
  // objeto (estable mientras el nodo viva; el VMA mantiene una ref al nodo).
  // -errno si esta fuera de rango (el proceso muere, como un SIGBUS).
  int (*get_page)(vfs_node_t *node, uint64_t pgoff, uint64_t *phys_out);

  // [LinuxKPI L4] Operaciones con el fd (el `struct file` de Linux). Todas
  // opcionales; si existen, el VFS las prefiere a las de nodo:
  //   read_fd/write_fd: `ubuf` es el puntero de USUARIO tal cual (el VFS no
  //     trocea ni copia) y `*pos` el offset del fd, que la operación avanza
  //     como quiera (pread/pwrite pasan una copia). Bytes, 0 o -errno.
  //   llseek: con el offset actual `cur`; nuevo offset (el VFS lo guarda en
  //     f->offset) o -errno.
  //   setfl: F_SETFL antes de aplicar `newflags` (O_NONBLOCK, O_ASYNC); si
  //     devuelve error, los flags no cambian. Aquí se engancha fasync.
  //     Tambien tras F_SETOWN (con los flags de siempre) para que el fichero
  //     vea el dueño nuevo (vfs_fd_owner).
  //   mmap_dev: mmap() del fichero. El VFS ya creó un VMA_DEV con referencia
  //     al fd (vma->file_fd, file_offset = offset); la operación rellena
  //     vma->dev_ops/dev_priv y mapea ahora o en el fallo de página. Si
  //     devuelve error el VFS deshace el VMA (sin llamar a dev_ops->close).
  int64_t (*read_fd)(struct file_descriptor *f, void *ubuf, size_t n,
                     uint64_t *pos);
  int64_t (*write_fd)(struct file_descriptor *f, const void *ubuf, size_t n,
                      uint64_t *pos);
  int64_t (*llseek)(struct file_descriptor *f, int64_t off, int whence,
                    uint64_t cur);
  int (*setfl)(struct file_descriptor *f, int newflags);
  int (*mmap_dev)(struct file_descriptor *f, struct process *proc,
                  struct vma *vma, uint64_t prot, uint64_t flags);
} vfs_ops_t;

struct vfs_node {
  char name[VFS_PATH_MAX];
  uint32_t flags;
  uint32_t mflags; // VFS_MS_* del mount por el que se llego (lo pone el lookup)
  size_t size;
  uint32_t inode;
  vfs_ops_t *ops;
  vfs_fs_ops_t *fs;
  void *priv;

  // [3.1] Symlink: destino tal cual.
  int is_symlink;
  char link_target[VFS_PATH_MAX];

  // [4.2] mtime en epoch UNIX (0 si el FS no lo soporta).
  int64_t mtime_sec;

  // [3.4.a] Modo POSIX completo (S_IF* | permisos | setuid/setgid/sticky).
  // Lo rellena cada FS. Sin fallback: si un FS no lo hace, sale 0.
  uint32_t mode;
  uint32_t uid;
  uint32_t gid;

  // [4.4] Device number para char/block devices. Formato Linux
  // (major<<8 | minor) para majors < 256, o (major<<20 | minor) para
  // majors grandes. Lo lee stat(2) para st_rdev. 0 para ficheros
  // regulares y directorios.
  uint32_t rdev;

  // [2.4] Refcount. 0 = solo el "ref primario" del lookup. Cada
  // consumidor que quiera mantener el nodo vivo hace vfs_node_ref(),
  // y vfs_node_free() decrementa. El nodo se destruye cuando todos
  // los dueños han soltado.
  int ref_count;

  // [dmesg] 1 = el offset del fd es un ÍNDICE de registro, no un
  // byte-count. vfs_read_for_proc avanzará f->offset en 1 tras cada
  // read() en lugar de por bytes leídos. Lo usa /dev/kmsg.
  int offset_is_index;

  // [ext2 E0.1] Metadatos que solo conocen los FS con inodos reales. 0 = el
  // FS no los rellena (stat usa el valor por defecto).
  uint32_t nlink;
  int64_t atime_sec;
  int64_t ctime_sec;
  uint64_t blocks; // unidades de 512 bytes
  // FUSE sin "default_permissions": los permisos los decide el demonio.
  int no_perm_check;
  // Espacio de montaje por cuyo arbol se llego (su `name` es relativo a el).
  void *mntns;
};

// ---------------------------------------------------------------------------
// Ops a nivel de FS. Cada implementación de FS (tarfs, fat32, ...) provee
// uno de estos structs y lo registra con vfs_mount.
//
// Semántica de lookup:
//   - path es el path RELATIVO al mount point, empezando por '/'.
//     Para un mount en "/" (root), path es el path normalizado completo.
//     Para un mount en "/mnt/sda1", lookup("/mnt/sda1/foo") invoca
//     fs->lookup(priv, "/foo"). lookup("/mnt/sda1") invoca
//     fs->lookup(priv, "/").
//   - Devuelve un vfs_node_t recién kmalloc'd (que el VFS liberará con
//     kfree cuando el último fd se cierre), o NULL si no existe.
// ---------------------------------------------------------------------------
// El ultimo montaje de `path` es dueño de su FS: al desaparecer el ultimo
// (umount, fin del espacio de montaje) se llama a ops->umount.
void vfs_set_mount_private(const char *path);

// Como se ve un montaje en /proc/mounts (FS con tipo, origen u opciones
// propios; FUSE).
// Descriptores por mensajes: readv/writev son UN mensaje.
#define VFS_MSG_SOCKET 1
#define VFS_MSG_FUSE 2
int vfs_fd_is_msg(void *proc, int fd);
int64_t vfs_msg_io(void *proc, int fd, void *kbuf, size_t n, int write);

struct vfs_mount_desc {
  char type[32];
  char source[64];
  char opts[64];
};

struct vfs_fs_ops {
  vfs_node_t *(*lookup)(void *fs_priv, const char *path);
  const char *name; // para logs

  // [4.1] Rellena `out` con info del FS. Opcional.
  int (*statfs)(void *fs_priv, struct vfs_statfs *out);

  // [ext2 E0.1] Opcionales (NULL = nada que hacer).
  //   umount: libera el estado del FS tras quitarlo de la tabla de mounts
  //     (lo llama vfs_umount_fs; vfs_umount a secas NO lo llama).
  //   sync:   vuelca la caché sucia del FS al medio (sync(2), apagado).
  void (*umount)(void *fs_priv);
  int (*sync)(void *fs_priv);
};

// Clave unica por FS montado (para st_dev, locks, etc.). ext2 y fat32
// comparten una tabla de ops entre todas sus instancias: sin esto / (ext2
// AURORALIVE) y /data (ext2 AURORADATA) dan el mismo st_dev y el mismo st_ino
// 2 en su raiz, y Wine confunde /data/x con Z:\x (no carga kernel32.dll).
// No se anade un campo a vfs_fs_ops_t para no cambiar el ABI de los .kur.
const void *vfs_node_sb(const vfs_node_t *n);

typedef struct file_descriptor {
  mutex_t lock;
  vfs_node_t *node;
  uint64_t offset;
  int flags;
  int ref_count;
  // [flock] Modo de advisory lock. 0 = sin lock, 1 = LOCK_SH, 2 = LOCK_EX.
  // Se aplica a nivel de (fs, inode) — dos fds distintos del mismo nodo
  // colisionan. El VFS no lo toca; solo syscall.c lo lee/escribe.
  // Al cerrar el fd no hay cleanup especial: el próximo flock sobre el
  // mismo inode ignora entradas con flock_mode == 0.
  int flock_mode;
  // [LinuxKPI L4] F_SETOWN: pid (> 0) o grupo (< 0) que recibe SIGIO con
  // O_ASYNC; 0 = nadie.
  int owner;
  // Cuantas de las ref_count son de epoll. Cuando solo quedan esas, el fichero
  // esta cerrado y epoll lo suelta (epoll_file_put). Con el cerrojo de epoll.c.
  int ep_refs;
  wait_queue_t read_wq;
  wait_queue_t write_wq;
  // Lecturas de lo que no es un fichero (sockets, eventfd, tty...): ver
  // fd_read_lock() en vfs.c. A cero ya vale como iniciado.
  mutex_t rd_lock;
} file_descriptor_t;

typedef struct {
  uint64_t inner; // próximo índice (tras mounts sintéticas) que se pedirá
  uint64_t probe; // posición del readdir del FS que le corresponde
  int valid;
} vfs_rd_cursor_t;

int vfs_readdir_node_c(vfs_node_t *node, uint64_t index, vfs_rd_cursor_t *cur,
                       vfs_dirent_t *out);

// getdents por lotes. El FS recorre el directorio desde `pos` (0 = principio;
// el resto son valores suyos, estables aunque se borren entradas) y llama a emit
// con cada entrada y la posicion siguiente; si emit devuelve != 0 no cabe y se
// para ahi. Sin iterate se usa ops->readdir, entrada a entrada.
typedef struct vfs_dirctx {
  uint64_t pos;
  int (*emit)(struct vfs_dirctx *c, const char *name, size_t nlen, uint64_t ino,
              uint32_t vfs_type, uint64_t next);
} vfs_dirctx_t;
typedef int (*vfs_iterate_fn)(vfs_node_t *dir, vfs_dirctx_t *c);

// Lookup que no repite trabajo: devuelve el nodo, o NULL. Con NULL, *pos = 0 si
// la ruta no existe; si no, path[0..*pos) es un symlink intermedio, `link` su
// destino (VFS_PATH_MAX) y el VFS sigue por ahi.
// Un lookup_ex sin nodo puede dejar en *pos el motivo si no es -ENOENT.
#define VFS_LK_ERR(e) ((size_t)0 - (size_t)(e))
typedef vfs_node_t *(*vfs_lookup_ex_fn)(void *fs_priv, const char *path,
                                        char *link, size_t *pos);
// Se registran aparte (no son campos de vfs_ops/vfs_fs_ops) para no cambiar el
// ABI de los .kur ya compilados.
void vfs_register_iterate(const vfs_ops_t *ops, vfs_iterate_fn fn);
void vfs_register_lookup_ex(const vfs_fs_ops_t *ops, vfs_lookup_ex_fn fn);
// getdents64 en `buf` (del kernel). Bytes, 0 al final, -EINVAL si no cabe ni una.
int64_t vfs_getdents(vfs_node_t *dir, uint64_t *pos, void *buf, size_t size);
// Nodo a cero sin limpiar los dos buffers de ruta (1 KiB).
vfs_node_t *vfs_node_new(void);
// Abre un nodo ya buscado (consume su referencia). `created`: lo acaba de crear
// este open y no se comprueban sus permisos.
int vfs_open_node_for_proc(void *proc_ptr, vfs_node_t *node, int flags,
                           int created);

// --- Init y mount ---
void vfs_init(void);

// Monta un FS en `path`. `path` se normaliza internamente.
// Devuelve 0 si OK, -EEXIST si ya hay un mount ahí, -EINVAL si los
// argumentos son inválidos, -ENOMEM si falla la reserva.
int vfs_mount(const char *path, vfs_fs_ops_t *ops, void *fs_priv);

// Desmonta el FS en `path`. Devuelve 0 si OK, -ENOENT si no existe,
// -EBUSY si hay otro mount anidado bajo ese path.
int vfs_umount(const char *path);
int vfs_drop_mounts_in_range(uint64_t base, uint64_t size); // al descargar un .kur

// [ext2 E0.1] Banderas de montaje (valores MS_* de Linux).
#define VFS_MS_RDONLY 1
#define VFS_MS_NOSUID 2
#define VFS_MS_NODEV 4
#define VFS_MS_NOEXEC 8
#define VFS_MS_SYNCHRONOUS 16
#define VFS_MS_NOATIME 1024

// Como vfs_umount, pero: -EBUSY si algún proceso tiene un fd o su cwd bajo
// `path`; vuelca el FS (ops->sync) y llama a ops->umount(priv) (libera el
// estado). Es lo que usa umount2(2).
int vfs_umount_fs(const char *path);

// Banderas (VFS_MS_*) del montaje que cubre `path`; 0 si ninguna.
unsigned long vfs_mount_flags(const char *path);
// Cambia las banderas del montaje que está exactamente en `path`.
int vfs_set_mount_flags(const char *path, unsigned long mflags);
// Vuelca todos los FS montados con ops->sync. Devuelve 0 si todos OK.
int vfs_sync_all(void);

// [2.2] pivot_root.
//
// Cambia la raíz del VFS: el mount que está exactamente en `new_root`
// pasa a ser `/`, y todo lo que estaba bajo él se reescribe quitando el
// prefijo. El antiguo `/` (y cualquier otro mount fuera de new_root) se
// mueve bajo `put_old` (que debe estar estrictamente bajo new_root).
//
// Semántica Linux-like, adaptada a la tabla de mounts plana de Aurora:
//   new_root = "/data", put_old = "/data/oldroot":
//     - mount "/data"   -> "/"
//     - mount "/"       -> "/oldroot"
//     - mount "/dev"    -> "/oldroot/dev"
//     - mount "/data/x" -> "/x"
//
// Restricciones:
//   - new_root no puede ser "/".
//   - put_old debe estar estrictamente bajo new_root.
//   - put_old debe existir y ser directorio.
//   - debe existir un mount exactamente en new_root.
//
// Devuelve 0 si OK, negativo en error (-EINVAL/-ENOENT/-ENOTDIR/-ENAMETOOLONG).
int vfs_pivot_root(const char *new_root, const char *put_old);

// [BIND] Monta `source_path` sobre `mount_path`. Ambos deben existir en
// el VFS. mount_path debe ser un directorio (o un punto de montaje
// válido). source_path debe ser un directorio.
//
// Uso típico: vfs_mount_bind("/bin", "/initrd/bin") para exponer el
// árbol de busybox en /bin sin duplicar binarios. Después de esto,
// vfs_lookup("/bin/ls") redirige a "/initrd/bin/ls".
//
// Devuelve 0 si OK, -EEXIST si ya hay algo montado en mount_path,
// -ENOENT si source_path no existe, -ENOTDIR si source_path no es
// directorio, -EINVAL si los paths son inválidos, -ENOMEM.
int vfs_mount_bind(const char *mount_path, const char *source_path);

// Espacios de montaje (CLONE_NEWNS). `ns` es opaco; NULL = el inicial.
void *vfs_mntns_clone(void *owner_userns);
void *vfs_mntns_get(void *ns);
void vfs_mntns_put(void *ns);
void *vfs_mntns_owner(void *ns);
int vfs_umount_detach(const char *path);
int vfs_mount_info(const char *path, uint32_t *locked, int *inherited, int *is_bind);
int vfs_mount_system(const char *target, const char *from, const char *sub);
int vfs_canon_path(const char *path, char *out, size_t outlen);

// Devuelve el fs_priv asociado al mount en `path`, o NULL si no existe.
// El puntero es válido hasta que se llame a vfs_umount sobre ese mount.
void *vfs_get_mount_priv(const char *path);

// --- Lookup ---
// Devuelve un nodo nuevo (propiedad del llamante, liberar con
// vfs_node_free) o NULL si no existe. El path se normaliza internamente.
vfs_node_t *vfs_lookup(const char *path);

// [3.1] Igual que vfs_lookup() pero NO sigue el symlink final. Si el
// path apunta a un symlink, devuelve el nodo del symlink con
// is_symlink=1 y link_target relleno. Se usa para lstat() y readlink().
vfs_node_t *vfs_lookup_nofollow(const char *path);
// Como las dos de arriba, y si no hay nodo deja en *err el motivo (-ENOENT,
// -ENOTDIR, -ELOOP, -ENAMETOOLONG).
vfs_node_t *vfs_lookup_err(const char *path, int no_follow, int *err);
// Ruta a la que lleva `path` tras seguir sus symlinks, exista o no el final
// (open(O_CREAT) por un enlace que cuelga). `out` de VFS_PATH_MAX.
int vfs_resolve_links(const char *path, char *out);
// vfs_node_t/vfs_stat_t: nlink o blocks a 0 de verdad (0 = "el FS no lo dice").
#define VFS_NLINK_NONE UINT32_MAX
#define VFS_BLOCKS_NONE UINT64_MAX

// [3.1] Lee el target de un symlink en `path`. Escribe hasta bufsize-1
// bytes + NUL. Devuelve la longitud SIN NUL, o -EINVAL si no es
// symlink, -ENOENT si no existe.
int vfs_readlink(const char *path, char *buf, size_t bufsize);

// [3.1] Crea un symlink `linkpath` -> `target`. `target` no se
// resuelve ni se valida. Devuelve -EROFS si el FS no lo soporta.
int vfs_symlink(const char *target, const char *linkpath);

// [PR 4.2] Operaciones de nombre (namespace).
// Estas funciones resuelven el path, localizan el directorio padre y
// delegan en el FS montado. No requieren un proceso (no tocan fds).
//
// Errores típicos:
//   -ENOENT      directorio padre no existe
//   -ENOTDIR     algún componente intermedio no es directorio
//   -EEXIST      ya existe un archivo/dir con ese nombre
//   -EROFS       el FS es read-only (o montado con VFS_MS_RDONLY)
//   -ENAMETOOLONG nombre no cabe (p.ej. >8.3 en FAT32 sin LFN)
//   -EINVAL      path inválido (raíz, "..", etc.)
int vfs_create(const char *path, uint32_t mode);
int vfs_mknod(const char *path, uint32_t mode, uint32_t rdev);
// Igual, pero `mode` conserva el tipo (S_IFSOCK/S_IFIFO): la usa bind() de AF_UNIX.
int vfs_mknod_raw(const char *path, uint32_t mode, uint32_t rdev);
int vfs_mkdir(const char *path, uint32_t mode);
int vfs_unlink(const char *path);

// [PR 4.3] Trunca el archivo en `path` a `new_size` bytes.
//   -ENOENT    si no existe
//   -EISDIR    si es un directorio
//   -EROFS     si el FS no soporta truncate
//   -EINVAL    si new_size es mayor que el actual (FAT32)
int vfs_truncate(const char *path, uint64_t new_size);

// [PR 4.4] Lee la entry `index` del directorio en `path`.
//   -ENOTDIR   si no es directorio
//   -EROFS     si el FS no soporta readdir
//   -ENOENT    si el path no existe
int vfs_readdir(const char *path, uint64_t index, vfs_dirent_t *out);

// [PR RENAME] Renombra o mueve `oldpath` a `newpath`.
//   -ENOENT   src no existe
//   (si dst existe, el FS decide: tmpfs y FAT32 sobrescriben como POSIX)
//   -EXDEV    src y dst en FS distintos
//   -EINVAL   path inválido
int vfs_rename(const char *oldpath, const char *newpath);

// [3.2] Crea `newpath` como hard link a `oldpath`. El inodo de
// oldpath se comparte con newpath. Si el FS no lo soporta:
//   - RO  → -EROFS
//   - resto → -EPERM
int vfs_link(const char *oldpath, const char *newpath);

// Libera un nodo devuelto por vfs_lookup. Llamar a ops->close y kfree.
void vfs_node_free(vfs_node_t *node);

void vfs_node_ref(vfs_node_t *node);

// Lee el archivo entero en un buffer kmalloc'd. El llamante hace kfree.
// Devuelve 0 si OK, negativo en error (incluido -EISDIR).
int vfs_read_all(const char *path, void **out_buf, size_t *out_size);

// [cwd] Resuelve `in` contra `cwd`. Si `in` es absoluto, ignora `cwd`.
// Si es relativo, une `cwd + "/" + in` y normaliza. Resuelve "." y "..".
// Devuelve 0 si OK, negativo si el path es inválido o no cabe.
int vfs_resolve_path(const char *cwd, const char *in, char *out, size_t outlen);

// --- FDs por proceso ---
int vfs_open_for_proc(void *proc_ptr, const char *path, int flags);
int vfs_close_for_proc(void *proc_ptr, int fd);
int64_t vfs_mmap_node_current(vfs_node_t *node, uint64_t addr, uint64_t len,
                              uint64_t prot, uint64_t flags, uint64_t off);
int64_t vfs_munmap_current(uint64_t addr, uint64_t len);
int vfs_open_nofollow_for_proc(void *proc_ptr, const char *path, int flags);
// Referencias a file_descriptor_t (SCM_RIGHTS): get toma una ref sobre el fd
// del proceso, put la suelta, install consume la ref en el primer fd libre.
file_descriptor_t *vfs_fd_get_ref(void *proc_ptr, int fd);
void vfs_fd_put_ref(file_descriptor_t *f);
file_descriptor_t *vfs_kernel_fd_new(vfs_node_t *node, int flags);
int vfs_fd_install_ref(void *proc_ptr, file_descriptor_t *f, int cloexec);

// [LinuxKPI L4] Nodos y fds para la capa (vfs.c). vfs_node_alloc da un nodo
// con ref_count 1 (se suelta con vfs_node_free; a 0 llama a ops->close).
vfs_node_t *vfs_node_alloc(const char *name, uint32_t vflags, uint32_t mode,
                           uint32_t rdev, vfs_ops_t *ops, void *priv,
                           uint64_t size);
void *vfs_node_get_priv(vfs_node_t *n);
vfs_ops_t *vfs_node_ops(vfs_node_t *n);
void vfs_node_set_priv(vfs_node_t *n, void *priv);
vfs_node_t *vfs_fd_node(file_descriptor_t *f);
int vfs_fd_flags(file_descriptor_t *f);
// fd del proceso actual con referencia (soltar con vfs_fd_put_ref), o NULL.
file_descriptor_t *vfs_fd_get_current(int fd);
// get_unused_fd_flags/fd_install/put_unused_fd en el proceso actual.
int vfs_fd_reserve(int cloexec);
int vfs_fd_install_node(int fd, vfs_node_t *node, int flags);
void vfs_fd_unreserve(int fd);
int64_t vfs_read_for_proc(void *proc_ptr, int fd, void *buf, size_t count);
// El fd es un flujo (tuberia, socket, tty) sin nada que leer ahora mismo.
int vfs_fd_would_block(void *proc_ptr, int fd);
int64_t vfs_write_for_proc(void *proc_ptr, int fd, const void *buf,
                           size_t count);
int64_t vfs_seek_for_proc(void *proc_ptr, int fd, int64_t offset, int whence);
// [LinuxKPI L4] Señal (SIGIO) a un dueño de F_SETOWN (pid > 0, grupo < 0).
int vfs_send_sigio(int owner, int sig);
int vfs_fd_owner(file_descriptor_t *f);
int vfs_fstat_for_proc(void *proc_ptr, int fd, vfs_stat_t *st);

int vfs_wait_readable(void *proc_ptr, int fd);
void vfs_notify_readable(file_descriptor_t *fd);
void vfs_notify_writable(file_descriptor_t *fd);

file_descriptor_t *vfs_create_stdio_fd(int stdio_type);

// [pipe] Crea una pareja de nodos VFS conectados por un pipe.
// Declaración aquí para que syscall.c pueda llamarla sin incluir
// kernel/pipe.h directamente.
int vfs_pipe_create(vfs_node_t **read_end, vfs_node_t **write_end);

// poll del nodo. Si node->ops->poll es NULL, devuelve (POLLIN|POLLOUT) siempre.
int vfs_node_poll(vfs_node_t *node, short events);

// ioctl del nodo. Si NULL, devuelve -ENOTTY.
int64_t vfs_node_ioctl(vfs_node_t *node, unsigned long req, uint64_t arg);

// ---------------------------------------------------------------------------
// [3.3.c] Iteración de mounts + readdir con merge de mounts hijas.
// ---------------------------------------------------------------------------

// Callback para vfs_for_each_mount. Devuelve 0 para continuar,
// != 0 para parar. Los punteros solo son válidos durante la llamada.
struct vfs_mount_desc;
typedef int (*vfs_mount_iter_cb_t)(const char *path, const char *fs_name,
                                   int is_bind, const char *bind_source,
                                   void *arg,
                                   const struct vfs_mount_desc *desc);
void vfs_for_each_mount(vfs_mount_iter_cb_t cb, void *arg);

// [3.3.c] Variante de vfs_readdir que opera sobre un nodo ya resuelto.
// El nodo debe tener node->name = path completo (lo garantiza
// vfs_lookup_rec). Esta variante es la que usa k_getdents64().
//
// A diferencia de vfs_readdir(path, ...), esta mergea las mounts cuyo
// padre es el directorio listado, para que `ls /` vea /dev y /proc
// aunque no existan como entries del FS subyacente.
int vfs_readdir_node(vfs_node_t *node, uint64_t index, vfs_dirent_t *out);

// [4.1] Info del FS montado que cubre `path`.
int vfs_statfs(const char *path, struct vfs_statfs *out);

// [4.2] Aplica mtime a un nodo. Path puede ser symlink (no lo sigue).
int vfs_utimes(const char *path, int64_t mtime_sec);

// [3.4.c] Cambia permisos. Comprueba euid==0 o euid==node->uid.
// Los bits S_ISUID/S_ISGID solo los puede poner root (simplificado).
// Devuelve -EPERM / -EROFS / -ENOENT.
int vfs_chmod(const char *path, uint32_t mode);

// [3.4.c] Cambia owner/group. Solo root. uid o gid = (uint32_t)-1
// deja el campo intacto. Devuelve -EPERM / -EROFS / -ENOENT.
int vfs_chown(const char *path, uint32_t uid, uint32_t gid);

// [3.4.c] Variantes sobre un fd abierto (fchmod/fchown).
int vfs_fchmod(file_descriptor_t *fd, uint32_t mode);
int vfs_fchown(file_descriptor_t *fd, uint32_t uid, uint32_t gid);

// [3.4.d] Comprueba si el proceso actual puede acceder al nodo con los
// bits pedidos. mask = combinación de VFS_R_OK|W_OK|X_OK (o VFS_F_OK).
//
// Devuelve 0 si permitido, -EACCES si no, -EINVAL si node==NULL.
// Root (euid==0) bypasea; el bit X de ficheros regulares se comprueba
// aparte en execve (Linux hace lo mismo: root no ejecuta sin ningún x).
int vfs_check_access(vfs_node_t *node, int mask);
// access(2): igual pero con uid/gid reales.
int vfs_check_access_real(vfs_node_t *node, int mask);

// [2.4] Devuelve el fs_ops del mount más específico que cubre `path`.
// NULL si no hay ningún mount aplicable.
struct vfs_fs_ops *vfs_get_mount_ops(const char *path);

int64_t vfs_pread_for_proc(void *proc_ptr, int fd, void *buf, size_t count,
                           uint64_t offset);
int64_t vfs_pwrite_for_proc(void *proc_ptr, int fd, const void *buf,
                            size_t count, uint64_t offset);

#endif