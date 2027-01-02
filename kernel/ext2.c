// kernel/ext2.c — ext2 (rev 0 y 1). E1: lectura. E2: escritura.
//
// Escritura (E2): sin journal. Al montar rw se borra EXT2_VALID_FS en el
// superbloque y se vuelca ANTES de tocar nada; vuelve a ponerse en sync/umount.
// Un fallo de corriente deja el FS "sucio" y el siguiente montaje es de solo
// lectura (e2fsck del host lo repara). Todo cambio de metadatos pasa por la
// caché de bloques (bcache) y todas las operaciones serializan en fs->lock.
//
// Todo lo que viene del disco se trata como hostil: cada número de bloque,
// de inodo, rec_len y longitud se valida antes de usarse. Un disco corrupto
// debe dar -EIO / NULL, nunca un fallo del kernel ni un bucle infinito.

#include "ext2.h"
#include "sched.h"

#pragma GCC diagnostic ignored "-Waddress-of-packed-member"

#include "bcache.h"
#include "heap.h"
#include "klog.h"
#include "cmdline.h"
#include "completion.h"
#include "kthread.h"
#include "mutex.h"
#include "paging.h"
#include "pmm.h"
#include "process.h"
#include "rtc.h"
#include "string.h"
#include "uaccess.h"

#define EXT2_MAGIC 0xEF53
#define EXT2_ROOT_INO 2
#define EXT2_NDIR_BLOCKS 12
#define EXT2_IND_BLOCK 12
#define EXT2_DIND_BLOCK 13
#define EXT2_TIND_BLOCK 14
#define EXT2_N_BLOCKS 15
#define EXT2_NAME_LEN 255
#define EXT2_MAX_BS 4096u
#define EXT2_GOOD_OLD_INODE_SIZE 128
#define EXT2_GOOD_OLD_FIRST_INO 11
#define EXT2_MAX_DIR_ENTRIES_PER_BLOCK 1024 // cota de pasos por bloque

// Features. Solo lectura: las ro_compat desconocidas no impiden leer.
#define EXT2_FEATURE_COMPAT_HAS_JOURNAL 0x0004
#define EXT2_FEATURE_INCOMPAT_FILETYPE 0x0002
#define EXT2_FEATURE_INCOMPAT_RECOVER 0x0004
// ext4 (E8): se lee, no se escribe. Journal sin recuperar: se lee tal cual.
#define EXT4_FEATURE_INCOMPAT_EXTENTS 0x0040
#define EXT4_FEATURE_INCOMPAT_64BIT 0x0080
#define EXT4_FEATURE_INCOMPAT_FLEX_BG 0x0200
#define EXT4_FEATURE_INCOMPAT_CSUM_SEED 0x2000
#define EXT4_FEATURE_INCOMPAT_LARGEDIR 0x4000
#define EXT4_EXTENTS_FL 0x00080000u
#define EXT4_EXT_MAGIC 0xF30A
#define EXT2_INCOMPAT_SUPPORTED                                              \
  (EXT2_FEATURE_INCOMPAT_FILETYPE | EXT2_FEATURE_INCOMPAT_RECOVER |          \
   EXT4_FEATURE_INCOMPAT_EXTENTS | EXT4_FEATURE_INCOMPAT_64BIT |             \
   EXT4_FEATURE_INCOMPAT_FLEX_BG | EXT4_FEATURE_INCOMPAT_CSUM_SEED |         \
   EXT4_FEATURE_INCOMPAT_LARGEDIR)
#define EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER 0x0001
#define EXT2_FEATURE_RO_COMPAT_LARGE_FILE 0x0002
#define EXT2_FEATURE_COMPAT_DIR_INDEX 0x0020
// Lo que sabemos escribir sin romper nada (el resto: montaje solo lectura).
#define EXT2_COMPAT_RW_OK 0x003F
// ext4 escribible (E9): extents, 64bit, flex_bg; huge_file/dir_nlink/extra_isize.
// Sigue en solo lectura con metadata_csum, uninit_bg, mmp, largedir o csum_seed.
#define EXT2_INCOMPAT_RW_OK (EXT2_FEATURE_INCOMPAT_FILETYPE | EXT4_FEATURE_INCOMPAT_EXTENTS | \
                             EXT4_FEATURE_INCOMPAT_64BIT | EXT4_FEATURE_INCOMPAT_FLEX_BG)
#define EXT2_RO_COMPAT_RW_OK (EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER | EXT2_FEATURE_RO_COMPAT_LARGE_FILE | 0x0008 | 0x0020 | 0x0040 | EXT4_RO_COMPAT_METADATA_CSUM)
#define EXT2_INDEX_FL 0x1000
// Flags de inodo que chattr puede cambiar (FS_IOC_SETFLAGS) y cuales se imponen.
#define EXT2_SYNC_FL 0x00000008u
#define EXT2_IMMUTABLE_FL 0x00000010u
#define EXT2_APPEND_FL 0x00000020u
#define EXT2_NODUMP_FL 0x00000040u
#define EXT2_NOATIME_FL 0x00000080u
#define EXT2_DIRSYNC_FL 0x00010000u
#define EXT2_USER_FLAGS (EXT2_SYNC_FL | EXT2_IMMUTABLE_FL | EXT2_APPEND_FL | \
                         EXT2_NODUMP_FL | EXT2_NOATIME_FL | EXT2_DIRSYNC_FL)
#define EXT2_PROTECT_FL (EXT2_IMMUTABLE_FL | EXT2_APPEND_FL)
#define FS_IOC_GETFLAGS_ 0x80086601UL
#define FS_IOC_SETFLAGS_ 0x40086602UL
#define FS_IOC_GETVERSION_ 0x80087601UL
#define EXT2_LINK_MAX 32000
#ifndef EXDEV
#define EXDEV 18
#endif
#define EXT2_XATTR_MAGIC 0xEA020000u

#define EXT2_STATE_VALID 0x0001
#define EXT2_STATE_ERROR 0x0002
#define EXT4_RO_COMPAT_METADATA_CSUM 0x0400u
static uint32_t ext4_crc32c(uint32_t crc, const void *buf, size_t len);
struct ext2_fs;
static int ext2_jnl_open(struct ext2_fs *fs);
static void ext2_jnl_close(struct ext2_fs *fs);
static int ext2_jnl_probe_fs(struct ext2_fs *fs);

typedef struct __attribute__((packed)) {
  uint32_t s_inodes_count, s_blocks_count, s_r_blocks_count;
  uint32_t s_free_blocks_count, s_free_inodes_count;
  uint32_t s_first_data_block, s_log_block_size, s_log_frag_size;
  uint32_t s_blocks_per_group, s_frags_per_group, s_inodes_per_group;
  uint32_t s_mtime, s_wtime;
  uint16_t s_mnt_count;
  int16_t s_max_mnt_count;
  uint16_t s_magic, s_state, s_errors, s_minor_rev;
  uint32_t s_lastcheck, s_checkinterval, s_creator_os, s_rev_level;
  uint16_t s_def_resuid, s_def_resgid;
  // rev 1
  uint32_t s_first_ino;
  uint16_t s_inode_size, s_block_group_nr;
  uint32_t s_feature_compat, s_feature_incompat, s_feature_ro_compat;
  uint8_t s_uuid[16];
  char s_volume_name[16];
} ext2_sb_t;

typedef struct __attribute__((packed)) {
  uint32_t bg_block_bitmap, bg_inode_bitmap, bg_inode_table;
  uint16_t bg_free_blocks_count, bg_free_inodes_count, bg_used_dirs_count;
  uint16_t bg_pad;
  uint32_t bg_reserved[3];
} ext2_gd_t;

typedef struct __attribute__((packed)) {
  uint16_t i_mode, i_uid;
  uint32_t i_size, i_atime, i_ctime, i_mtime, i_dtime;
  uint16_t i_gid, i_links_count;
  uint32_t i_blocks, i_flags, i_osd1;
  uint32_t i_block[EXT2_N_BLOCKS];
  uint32_t i_generation, i_file_acl, i_size_high, i_faddr;
  uint8_t i_frag, i_fsize;
  uint16_t i_pad1;
  uint16_t i_uid_high, i_gid_high;
  uint32_t i_reserved2;
} ext2_inode_t; // los 128 bytes originales

typedef struct __attribute__((packed)) {
  uint32_t inode;
  uint16_t rec_len;
  uint8_t name_len, file_type;
  // char name[]
} ext2_dirent_t;

typedef struct {
  uint32_t inode_table; // 0 = descriptor inválido
  uint32_t block_bitmap, inode_bitmap; // 0 = grupo inutilizable para escribir
  uint32_t free_blocks, free_inodes, used_dirs;
  uint16_t flags;         // bg_flags (INODE_UNINIT 1, BLOCK_UNINIT 2, ITABLE_ZEROED 4)
  uint32_t itable_unused; // bg_itable_unused (solo con metadata_csum)
  uint8_t gd_dirty; // falta pasar los contadores y sumas al descriptor en disco
  // Con journal: bloques ya libres en el bitmap (la liberacion va en la misma
  // transaccion que quien los solto) pero que aun no se pueden volver a dar.
  uint8_t *busy;
  uint32_t nbusy;
} ext2_group_t;

typedef struct ext2_pg {
  struct ext2_pg *next;
  struct ext2_pg *hnext; // cadena de ip->pg_hash
  uint64_t pgoff; // página de 4 KiB dentro del fichero
  uint64_t phys;
  struct ext2_pg *wnext; // ip->wpages: algun proceso la tiene con escritura
  uint8_t wr;
} ext2_pg_t;

// Inodo en memoria, compartido por todos los nodos VFS abiertos sobre él.
// Toda modificación se escribe en la bcache (write_inode) al terminar la
// operación, así que la bcache es siempre la verdad.
// Los que nadie usa se quedan en memoria (fs->idle) hasta EXT2_IDLE_MAX.
typedef struct ext2_ino {
  struct ext2_ino *next, *prev; // fs->icache (en uso) o fs->idle (sin usar)
  struct ext2_ino *hnext;       // fs->ihash
  uint32_t ino;
  int refs;
  ext2_inode_t di;
  uint64_t size;
  uint32_t goal; // último bloque asignado (localidad)
  // Ventana reservada para las siguientes asignaciones de este fichero (solo en
  // memoria: marcada en gr->busy). Ver ext2_alloc_for().
  uint32_t rsv_blk, rsv_n;
  int live;      // tenía enlaces al cargarse: puede evictarse
  int orphan;    // está en la lista de huérfanos del superbloque
  uint8_t warmed;   // precarga de mmap ya pedida
  uint64_t ra_next; // fin de la última lectura (detecta lectura secuencial)
  // Ultimo tramo contiguo encontrado: bloques [ce_l, ce_l+ce_n) en ce_p.
  // Solo lo invalida liberar bloques (ext2_trunc_blocks).
  uint64_t ce_l;
  uint32_t ce_p, ce_n;
  // Directorios: indice exacto nombre -> posicion (ver ext2_didx_build).
  struct ext2_didx *dx;
  uint32_t dx_n, dx_cap;
  uint8_t dx_cold; // busquedas por htree antes de construirlo
  // En los bloques < dh_lblk no cabe una entrada de dh_need bytes o mas.
  uint32_t dh_lblk, dh_need;
  ext2_pg_t *pages; // páginas mapeadas (MAP_SHARED, o MAP_PRIVATE compartido)
  ext2_pg_t **pg_hash; // EXT2_PG_HASH cubetas por pgoff (se crea con la 1a página)
  uint32_t npages;
  ext2_pg_t *wpages; // las que pueden tener escrituras que volcar
} ext2_ino_t;

typedef struct ext2_fs {
  block_device_t *bdev;
  uint32_t bs, log_bs;
  uint32_t inodes_count, blocks_count, r_blocks_count;
  uint32_t free_blocks, free_inodes;
  uint32_t first_data_block, blocks_per_group, inodes_per_group;
  uint32_t inode_size, first_ino, ngroups;
  uint32_t compat, incompat, ro_compat;
  uint32_t journal_ino; // s_journal_inum (jbd2 interno)
  uint32_t gdsz;        // tamaño del descriptor de grupo (32, o 64 con 64bit)
  int csum;             // metadata_csum activo
  int jn_ok;            // journal interno que sabemos escribir
  struct ext2_jnl *jn;  // journal activo (solo con el FS montado rw)
  uint32_t csum_seed;   // crc32c(~0, uuid)
  uint32_t gdt_blocks, resgdt;
  int filetype;
  ext2_group_t *groups;
  mutex_t lock; // serializa TODAS las operaciones del FS
  // E2
  int rw;         // montado para escritura
  int rev1;
  int disk_clean; // el superbloque en disco lleva VALID_FS
  int mnt_pending; // al primer sb_store: s_mnt_count++ y s_mtime
  uint32_t counts_fixed; // grupos cuyos contadores corrigió ext2_check()
  uint32_t s_state;
  int err_new; // ERROR_FS recien puesto: aun no esta en el superbloque del disco
  uint32_t gen;   // sube con cada cambio de directorio (invalida cursores)
  uint32_t itable_blocks, bad_groups;
  ext2_ino_t *icache; // inodos con referencias
  ext2_ino_t *idle, *idle_tail; // sin referencias, el mas reciente delante
  uint32_t nidle;
  ext2_ino_t **ihash; // EXT2_IHASH cubetas por numero de inodo
  size_t dx_bytes;    // memoria en indices de directorio
  uint32_t gd_ndirty, gd_list[32]; // grupos con gd_dirty (si caben)
  int rd_inflight; // lecturas copiando bloques sin fs->lock
  // Con fs->lock: si no es NULL, ext2_map no lee del disco; apunta aqui el bloque
  // de indices que le falta y falla (ext2_map_load lo trae sin el cerrojo).
  // Lo mismo hacen las busquedas en directorios y la lectura de inodos.
  uint32_t *map_miss;
  uint32_t miss_run; // bloques seguidos que conviene traer con *map_miss
  // Liberaciones diferidas hasta que el inodo/dir que dejó de apuntar esté en
  // disco (barrera): evita que un corte deje un bloque libre y reutilizado
  // mientras otro inodo sin volcar aún lo referencia.
  struct ext2_run *pend_blk; // tramos
  uint32_t *pend_ino;
  uint32_t pend_gen; // sube al vaciar las listas
  uint32_t pend_keep; // tramos ya contados por un volcado en marcha: no crecen
  uint32_t hash_seed[4]; // s_hash_seed (htree)
  uint8_t hash_unsigned; // s_flags & UNSIGNED_HASH
  uint8_t dx_ok;         // búsqueda por htree activa (se apaga si se contradice)
  uint32_t dx_neg_checked; // negativos de htree contrastados con el escaneo lineal
  uint64_t dx_hits, dx_walks;
  uint32_t nbusy; // suma de los nbusy de los grupos
  uint32_t npend_blk, cap_blk, npend_ino, cap_ino;
} ext2_fs_t;
static void ext2_mark_error(ext2_fs_t *fs);

struct ext2_run {
  uint32_t pblk, run;
};

typedef struct {
  ext2_fs_t *fs;
  uint32_t ino;
  ext2_ino_t *ip; // inodo compartido
  // Cursor de readdir (acelera getdents secuencial): próximo índice y su
  // posición (bloque lógico, desplazamiento) en el directorio.
  uint64_t rd_index;
  uint32_t rd_lblk, rd_off, rd_gen;
} ext2_node_t;

static vfs_ops_t ext2_node_ops;
static vfs_fs_ops_t ext2_fs_ops;

static inline uint16_t u16(const void *p) {
  uint16_t v;
  memcpy(&v, p, 2);
  return v;
}

// ---------------------------------------------------------------------------
// Inodos
// ---------------------------------------------------------------------------
#define EXT2_ITABLE_RA 16u // bloques de la tabla de inodos por lectura
// Bloque de metadatos (indices, directorio, tabla de inodos).
static bc_buf_t *ext2_map_get(ext2_fs_t *fs, uint32_t blk) {
  if (!fs->map_miss)
    return bc_get(fs->bdev, blk, fs->bs);
  bc_buf_t *b = bc_get_cached(fs->bdev, blk, fs->bs);
  if (!b) {
    *fs->map_miss = blk;
    fs->miss_run = 1;
  }
  return b;
}
// Lo ultimo fallo solo porque habia que leer del disco: repetir tras ext2_map_load.
static inline int ext2_missed(const ext2_fs_t *fs) {
  return fs->map_miss && *fs->map_miss;
}

// Lee `blk` (y los miss_run - 1 siguientes) SIN fs->lock (se suelta y se vuelve a
// coger).
static void ext2_map_load(ext2_fs_t *fs, uint32_t blk) {
  uint32_t run = fs->miss_run;
  __atomic_fetch_add(&fs->rd_inflight, 1, __ATOMIC_ACQUIRE);
  mutex_unlock(&fs->lock);
  if (run > 1)
    bc_readahead(fs->bdev, blk, run, fs->bs);
  bc_buf_t *b = bc_get(fs->bdev, blk, fs->bs);
  if (b)
    bc_put(b);
  __atomic_fetch_sub(&fs->rd_inflight, 1, __ATOMIC_RELEASE);
  mutex_lock(&fs->lock);
}

// Ejecuta `expr` sin leer del disco con fs->lock: si falta un bloque lo trae sin
// el y repite. Tras EXT2_NL_TRIES (la cache lo ha vuelto a echar) lo hace con el
// cerrojo. Todo lo leido antes del cerrojo puede haber cambiado al volver.
#define EXT2_NL_TRIES 256
#define EXT2_NOLOCK_IO(fs, expr)                                               \
  do {                                                                         \
    int tries_ = 0;                                                            \
    for (;; tries_++) {                                                        \
      uint32_t miss_ = 0;                                                      \
      (fs)->map_miss = tries_ < EXT2_NL_TRIES ? &miss_ : NULL;                 \
      expr;                                                                    \
      (fs)->map_miss = NULL;                                                   \
      if (!miss_)                                                              \
        break;                                                                 \
      ext2_map_load(fs, miss_);                                                \
    }                                                                          \
  } while (0)

static int ext2_read_inode(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *out) {
  if (ino == 0 || ino > fs->inodes_count)
    return -EINVAL;
  uint32_t grp = (ino - 1) / fs->inodes_per_group;
  uint32_t idx = (ino - 1) % fs->inodes_per_group;
  if (grp >= fs->ngroups || fs->groups[grp].inode_table == 0)
    return -EIO;
  uint64_t byte = (uint64_t)idx * fs->inode_size;
  uint64_t blk = (uint64_t)fs->groups[grp].inode_table + byte / fs->bs;
  uint32_t off = (uint32_t)(byte % fs->bs);
  if (blk >= fs->blocks_count || off + sizeof(*out) > fs->bs)
    return -EIO;
  bc_buf_t *b = ext2_map_get(fs, (uint32_t)blk);
  if (!b) {
    // Los inodos de un directorio estan juntos: se trae el trozo de la tabla.
    if (ext2_missed(fs)) {
      uint32_t t = fs->groups[grp].inode_table, rel = (uint32_t)(blk - t);
      uint32_t first = t + (rel & ~(EXT2_ITABLE_RA - 1));
      uint32_t end = first + EXT2_ITABLE_RA, tend = t + fs->itable_blocks;
      if (end > tend)
        end = tend;
      if (blk < end) {
        *fs->map_miss = bc_present(fs->bdev, first) ? (uint32_t)blk : first;
        fs->miss_run = end - *fs->map_miss;
        // Que el tramo llegue al bloque pedido aunque haya otros ya en memoria.
        for (uint32_t x = *fs->map_miss; x < blk; x++)
          if (bc_present(fs->bdev, x)) {
            *fs->map_miss = (uint32_t)blk;
            fs->miss_run = end - (uint32_t)blk;
            break;
          }
      }
    }
    return -EIO;
  }
  memcpy(out, (uint8_t *)bc_data(b) + off, sizeof(*out));
  bc_put(b);
  return 0;
}

// ext4: busca `lblk` en el árbol de extents (cabecera en i_block o en un
// bloque). *out = 0 para un hueco o un extent sin inicializar (lee ceros).
// *run = cuantos bloques seguidos desde lblk estan igual (contiguos en disco, o
// todos hueco); como minimo 1.
static int ext4_extent_run(ext2_fs_t *fs, const ext2_inode_t *di, uint64_t lblk,
                           uint32_t *out, uint32_t *run) {
  const uint8_t *node = (const uint8_t *)di->i_block;
  size_t nbytes = sizeof(di->i_block);
  bc_buf_t *held = NULL;
  uint64_t lim = 1ULL << 32; // primer bloque que ya no cubre este nodo
  *out = 0;
  *run = 1;
  int want = -1;
  for (int level = 0; level < 8; level++) {
    uint16_t magic, entries, maxe, depth;
    memcpy(&magic, node, 2);
    memcpy(&entries, node + 2, 2);
    memcpy(&maxe, node + 4, 2);
    memcpy(&depth, node + 6, 2);
    if (magic != EXT4_EXT_MAGIC || entries > maxe ||
        12u + (size_t)entries * 12u > nbytes || depth > 5 ||
        (want >= 0 && depth != want)) {
      bc_put(held);
      return -EIO;
    }
    want = depth - 1;
    // Ultima entrada con primer bloque <= lblk.
    int lo = 0, hi = entries;
    while (lo < hi) {
      int m = (lo + hi) / 2;
      uint32_t eb;
      memcpy(&eb, node + 12 + (size_t)m * 12, 4);
      if (eb <= lblk)
        lo = m + 1;
      else
        hi = m;
    }
    if (lo < entries) {
      uint32_t eb;
      memcpy(&eb, node + 12 + (size_t)lo * 12, 4);
      if (eb < lim)
        lim = eb;
    }
    const uint8_t *e = lo ? node + 12 + (size_t)(lo - 1) * 12 : NULL;
    if (depth == 0) {
      int rc = 0;
      uint64_t left = lim > lblk ? lim - lblk : 1;
      if (e) {
        uint32_t eb, plo;
        uint16_t len, phi;
        memcpy(&eb, e, 4);
        memcpy(&len, e + 4, 2);
        memcpy(&phi, e + 6, 2);
        memcpy(&plo, e + 8, 4);
        uint32_t n = len > 32768 ? (uint32_t)len - 32768 : len;
        if (lblk - eb < n) {
          left = n - (lblk - eb);
          if (len <= 32768) {
            uint64_t pb = ((uint64_t)phi << 32 | plo) + (lblk - eb);
            if (pb == 0 || pb + left > fs->blocks_count)
              rc = -EIO;
            else
              *out = (uint32_t)pb;
          }
        }
      }
      *run = left > 0x7fffffff ? 0x7fffffff : (uint32_t)left;
      bc_put(held);
      return rc;
    }
    if (!e) {
      bc_put(held);
      if (lim > lblk)
        *run = lim - lblk > 0x7fffffff ? 0x7fffffff : (uint32_t)(lim - lblk);
      return 0; // antes del primer extent: hueco
    }
    uint32_t clo;
    uint16_t chi;
    memcpy(&clo, e + 4, 4);
    memcpy(&chi, e + 8, 2);
    bc_put(held);
    held = NULL;
    if (clo == 0 || chi != 0 || clo >= fs->blocks_count)
      return -EIO;
    held = ext2_map_get(fs, clo);
    if (!held)
      return -EIO;
    node = bc_data(held);
    nbytes = fs->bs;
  }
  bc_put(held);
  return -EIO;
}
static int ext4_extent_map(ext2_fs_t *fs, const ext2_inode_t *di, uint64_t lblk,
                           uint32_t *out) {
  uint32_t run;
  return ext4_extent_run(fs, di, lblk, out, &run);
}

// Bloque físico del bloque lógico `lblk`. *out = 0 para un hueco.
static int ext2_bmap(ext2_fs_t *fs, const ext2_inode_t *di, uint64_t lblk,
                     uint32_t *out) {
  if ((fs->incompat & EXT4_FEATURE_INCOMPAT_EXTENTS) &&
      (di->i_flags & EXT4_EXTENTS_FL))
    return ext4_extent_map(fs, di, lblk, out);
  uint32_t apb = fs->bs / 4;
  uint32_t ptr;
  int depth;
  uint32_t idx[3];

  if (lblk < EXT2_NDIR_BLOCKS) {
    ptr = di->i_block[lblk];
    depth = 0;
  } else {
    lblk -= EXT2_NDIR_BLOCKS;
    if (lblk < apb) {
      ptr = di->i_block[EXT2_IND_BLOCK];
      depth = 1;
      idx[0] = (uint32_t)lblk;
    } else if ((lblk -= apb) < (uint64_t)apb * apb) {
      ptr = di->i_block[EXT2_DIND_BLOCK];
      depth = 2;
      idx[0] = (uint32_t)(lblk / apb);
      idx[1] = (uint32_t)(lblk % apb);
    } else if ((lblk -= (uint64_t)apb * apb) < (uint64_t)apb * apb * apb) {
      ptr = di->i_block[EXT2_TIND_BLOCK];
      depth = 3;
      idx[0] = (uint32_t)(lblk / ((uint64_t)apb * apb));
      idx[1] = (uint32_t)((lblk / apb) % apb);
      idx[2] = (uint32_t)(lblk % apb);
    } else {
      *out = 0;
      return 0; // más allá del máximo direccionable
    }
  }

  for (int d = 0; d < depth; d++) {
    if (ptr == 0) {
      *out = 0;
      return 0;
    }
    if (ptr < fs->first_data_block || ptr >= fs->blocks_count)
      return -EIO;
    bc_buf_t *b = ext2_map_get(fs, ptr);
    if (!b)
      return -EIO;
    memcpy(&ptr, (uint8_t *)bc_data(b) + (size_t)idx[d] * 4, 4);
    bc_put(b);
  }
  if (ptr != 0 && (ptr < fs->first_data_block || ptr >= fs->blocks_count))
    return -EIO;
  *out = ptr;
  return 0;
}

static int ext2_path(const ext2_fs_t *fs, uint64_t lblk, uint32_t idx[4]);

// Como ext2_bmap, con la longitud del tramo contiguo y recordando el ultimo.
static int ext2_map(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lblk, uint32_t *out,
                    uint32_t *run) {
  if (lblk - ip->ce_l < ip->ce_n) {
    uint32_t d = (uint32_t)(lblk - ip->ce_l);
    *out = ip->ce_p + d;
    *run = ip->ce_n - d;
    return 0;
  }
  int rc;
  *run = 1;
  if ((fs->incompat & EXT4_FEATURE_INCOMPAT_EXTENTS) &&
      (ip->di.i_flags & EXT4_EXTENTS_FL)) {
    rc = ext4_extent_run(fs, &ip->di, lblk, out, run);
  } else {
    rc = ext2_bmap(fs, &ip->di, lblk, out);
    // Punteros sueltos: los siguientes del mismo bloque de indices, si siguen.
    uint32_t idx[4];
    int d;
    if (rc == 0 && *out && (d = ext2_path(fs, lblk, idx)) >= 0) {
      uint32_t n = 1;
      if (d == 0) {
        while (idx[0] + n < EXT2_NDIR_BLOCKS &&
               ip->di.i_block[idx[0] + n] == *out + n)
          n++;
      } else {
        uint32_t p = ip->di.i_block[idx[0]];
        bc_buf_t *b = NULL;
        for (int l = 1; l <= d; l++) {
          b = p && p < fs->blocks_count ? bc_get_cached(fs->bdev, p, fs->bs) : NULL;
          if (!b)
            break;
          if (l < d) {
            p = ((uint32_t *)bc_data(b))[idx[l]];
            bc_put(b);
          }
        }
        if (b) {
          const uint32_t *e = bc_data(b);
          while (idx[d] + n < fs->bs / 4 && e[idx[d] + n] == *out + n)
            n++;
          bc_put(b);
        }
      }
      if ((uint64_t)*out + n > fs->blocks_count)
        n = 1;
      *run = n;
    }
  }
  if (rc == 0 && *out) {
    ip->ce_l = lblk;
    ip->ce_p = *out;
    ip->ce_n = *run;
  }
  return rc;
}
static inline int ext2_imap(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lblk,
                            uint32_t *out) {
  uint32_t run;
  return ext2_map(fs, ip, lblk, out, &run);
}

static uint64_t ext2_file_size(const ext2_fs_t *fs, const ext2_inode_t *di) {
  uint64_t sz = di->i_size;
  if ((di->i_mode & S_IFMT) == S_IFREG &&
      (fs->ro_compat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE))
    sz |= (uint64_t)di->i_size_high << 32;
  return sz;
}

// Lee hasta `size` bytes del inodo desde `offset`. Bytes leídos o -errno.
// Ante un fallo de caché trae de una sola petición todos los bloques
// físicamente contiguos que pide la lectura más `extra` de lectura anticipada
// (máx. 64): una petición grande al disco en vez de una por bloque de 4 KiB.
static int64_t ext2_read_data_x(ext2_fs_t *fs, ext2_ino_t *ip,
                                uint64_t fsize, uint64_t offset, size_t size,
                                void *buf, uint32_t extra) {
  if (offset >= fsize || size == 0)
    return 0;
  if (size > fsize - offset)
    size = (size_t)(fsize - offset);
  uint8_t *dst = buf;
  size_t done = 0;
  uint64_t flast = (fsize + fs->bs - 1) / fs->bs; // bloques lógicos del fichero
  while (done < size) {
    uint64_t pos = offset + done;
    uint64_t lblk = pos / fs->bs;
    uint32_t boff = (uint32_t)(pos % fs->bs);
    size_t n = fs->bs - boff;
    if (n > size - done)
      n = size - done;
    uint32_t pblk, have;
    int rc = ext2_map(fs, ip, lblk, &pblk, &have);
    if (rc != 0)
      return done ? (int64_t)done : rc;
    if (pblk == 0) {
      memset(dst + done, 0, n);
    } else {
      bc_buf_t *b = bc_get_cached(fs->bdev, pblk, fs->bs);
      if (!b && fs->map_miss) {
        *fs->map_miss = pblk;
        fs->miss_run = 1;
        return -EIO;
      }
      if (!b) {
        uint64_t want = ((size - done) + boff + fs->bs - 1) / fs->bs + extra;
        if (want > flast - lblk)
          want = flast - lblk;
        if (want > 128)
          want = 128;
        uint32_t run = have < want ? have : (uint32_t)want;
        if (run > 1)
          bc_readahead(fs->bdev, pblk, run, fs->bs);
        b = bc_get(fs->bdev, pblk, fs->bs);
      }
      if (!b)
        return done ? (int64_t)done : -EIO;
      memcpy(dst + done, (uint8_t *)bc_data(b) + boff, n);
      bc_put(b);
    }
    done += n;
  }
  return (int64_t)done;
}

static int64_t ext2_read_data(ext2_fs_t *fs, ext2_ino_t *ip,
                              uint64_t fsize, uint64_t offset, size_t size,
                              void *buf) {
  return ext2_read_data_x(fs, ip, fsize, offset, size, buf, 0);
}

// ---------------------------------------------------------------------------
// Directorios
// ---------------------------------------------------------------------------
// Valida la entrada en `p` (dentro de un bloque de `bs` bytes, en off).
static int ext2_dirent_ok(const ext2_fs_t *fs, const uint8_t *blk, uint32_t off,
                          uint16_t *rec_len, uint32_t *ino, uint8_t *nlen) {
  if (off + 8 > fs->bs)
    return 0;
  ext2_dirent_t d;
  memcpy(&d, blk + off, sizeof(d));
  if (d.rec_len < 8 || (d.rec_len & 3) || off + d.rec_len > fs->bs)
    return 0;
  if ((uint32_t)8 + d.name_len > d.rec_len)
    return 0;
  *rec_len = d.rec_len;
  *ino = d.inode;
  *nlen = d.name_len;
  return 1;
}

// Busca `name` en el bloque lógico `l` de un directorio. 1 = encontrado,
// 0 = no está en este bloque, -errno.
static int ext2_blk_search(ext2_fs_t *fs, const ext2_inode_t *di, uint64_t l,
                           const char *name, size_t nlen, uint32_t *ino_out) {
  uint32_t pblk;
  int rc = ext2_bmap(fs, di, l, &pblk);
  if (rc != 0)
    return rc;
  if (pblk == 0)
    return 0;
  bc_buf_t *b = ext2_map_get(fs, pblk);
  if (!b)
    return -EIO;
  const uint8_t *blk = bc_data(b);
  uint32_t off = 0;
  int bad = 0;
  for (int steps = 0; off < fs->bs && steps < EXT2_MAX_DIR_ENTRIES_PER_BLOCK;
       steps++) {
    uint16_t rl;
    uint32_t ino;
    uint8_t nl;
    if (!ext2_dirent_ok(fs, blk, off, &rl, &ino, &nl)) {
      bad = 1;
      break;
    }
    if (ino != 0 && nl == nlen && memcmp(blk + off + 8, name, nlen) == 0) {
      bc_put(b);
      if (ino > fs->inodes_count)
        return -EIO;
      *ino_out = ino;
      return 1;
    }
    off += rl;
  }
  bc_put(b);
  if (bad) {
    ext2_mark_error(fs);
    LOG_WARN("[EXT2] %s: directorio corrupto (bloque lógico %llu)",
             fs->bdev->name, (unsigned long long)l);
    return -EIO;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// htree (EXT2_INDEX_FL): hash de nombres (legacy, half_md4, tea; con y sin
// signo) como el del kernel Linux, y descenso por el índice hasta la hoja.
// ---------------------------------------------------------------------------
static inline uint32_t dx_rol(uint32_t v, int s) { return (v << s) | (v >> (32 - s)); }

static void dx_str2hashbuf(const char *msg, int len, uint32_t *buf, int num,
                           int uns) {
  uint32_t pad = (uint32_t)len | ((uint32_t)len << 8);
  pad |= pad << 16;
  uint32_t val = pad;
  if (len > num * 4)
    len = num * 4;
  for (int i = 0; i < len; i++) {
    int32_t c = uns ? (int32_t)(uint8_t)msg[i] : (int32_t)(int8_t)msg[i];
    val = (uint32_t)c + (val << 8);
    if ((i % 4) == 3) {
      *buf++ = val;
      val = pad;
      num--;
    }
  }
  if (--num >= 0)
    *buf++ = val;
  while (--num >= 0)
    *buf++ = pad;
}

static void dx_tea(uint32_t buf[4], const uint32_t in[4]) {
  uint32_t sum = 0, b0 = buf[0], b1 = buf[1];
  uint32_t a = in[0], b = in[1], c = in[2], d = in[3];
  for (int n = 0; n < 16; n++) {
    sum += 0x9E3779B9u;
    b0 += ((b1 << 4) + a) ^ (b1 + sum) ^ ((b1 >> 5) + b);
    b1 += ((b0 << 4) + c) ^ (b0 + sum) ^ ((b0 >> 5) + d);
  }
  buf[0] += b0;
  buf[1] += b1;
}

#define DX_F(x, y, z) ((z) ^ ((x) & ((y) ^ (z))))
#define DX_G(x, y, z) (((x) & (y)) + (((x) ^ (y)) & (z)))
#define DX_H(x, y, z) ((x) ^ (y) ^ (z))
#define DX_ROUND(f, a, b, c, d, x, s) ((a) += f(b, c, d) + (x), (a) = dx_rol((a), (s)))
static void dx_half_md4(uint32_t buf[4], const uint32_t in[8]) {
  uint32_t a = buf[0], b = buf[1], c = buf[2], d = buf[3];
  const uint32_t K2 = 013240474631UL, K3 = 015666365641UL;
  DX_ROUND(DX_F, a, b, c, d, in[0], 3);
  DX_ROUND(DX_F, d, a, b, c, in[1], 7);
  DX_ROUND(DX_F, c, d, a, b, in[2], 11);
  DX_ROUND(DX_F, b, c, d, a, in[3], 19);
  DX_ROUND(DX_F, a, b, c, d, in[4], 3);
  DX_ROUND(DX_F, d, a, b, c, in[5], 7);
  DX_ROUND(DX_F, c, d, a, b, in[6], 11);
  DX_ROUND(DX_F, b, c, d, a, in[7], 19);
  DX_ROUND(DX_G, a, b, c, d, in[1] + K2, 3);
  DX_ROUND(DX_G, d, a, b, c, in[3] + K2, 5);
  DX_ROUND(DX_G, c, d, a, b, in[5] + K2, 9);
  DX_ROUND(DX_G, b, c, d, a, in[7] + K2, 13);
  DX_ROUND(DX_G, a, b, c, d, in[0] + K2, 3);
  DX_ROUND(DX_G, d, a, b, c, in[2] + K2, 5);
  DX_ROUND(DX_G, c, d, a, b, in[4] + K2, 9);
  DX_ROUND(DX_G, b, c, d, a, in[6] + K2, 13);
  DX_ROUND(DX_H, a, b, c, d, in[3] + K3, 3);
  DX_ROUND(DX_H, d, a, b, c, in[7] + K3, 9);
  DX_ROUND(DX_H, c, d, a, b, in[2] + K3, 11);
  DX_ROUND(DX_H, b, c, d, a, in[6] + K3, 15);
  DX_ROUND(DX_H, a, b, c, d, in[1] + K3, 3);
  DX_ROUND(DX_H, d, a, b, c, in[5] + K3, 9);
  DX_ROUND(DX_H, c, d, a, b, in[0] + K3, 11);
  DX_ROUND(DX_H, b, c, d, a, in[4] + K3, 15);
  buf[0] += a;
  buf[1] += b;
  buf[2] += c;
  buf[3] += d;
}

static uint32_t dx_hack_hash(const char *name, int len, int uns) {
  uint32_t hash0 = 0x12a3fe2d, hash1 = 0x37abe8f9;
  while (len--) {
    int32_t c = uns ? (int32_t)(uint8_t)*name : (int32_t)(int8_t)*name;
    name++;
    uint32_t hash = hash1 + (hash0 ^ (uint32_t)(c * 7152373));
    if (hash & 0x80000000u)
      hash -= 0x7fffffffu;
    hash1 = hash0;
    hash0 = hash;
  }
  return hash0 << 1;
}

// Hash mayor (bit 0 a cero) de `name`; ver = 0 legacy, 1 half_md4, 2 tea,
// 3..5 sus variantes sin signo. -1 si la versión no se conoce.
static int dx_hash(const ext2_fs_t *fs, int ver, const char *name, int len,
                   uint32_t *out) {
  uint32_t buf[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
  if (fs->hash_seed[0] | fs->hash_seed[1] | fs->hash_seed[2] | fs->hash_seed[3])
    memcpy(buf, fs->hash_seed, sizeof(buf));
  uint32_t hash, in[8];
  int uns = 0;
  const char *p = name;
  int left = len;
  switch (ver) {
  case 3: // legacy sin signo
    hash = dx_hack_hash(name, len, 1);
    break;
  case 0:
    hash = dx_hack_hash(name, len, 0);
    break;
  case 4: // half_md4 sin signo
    uns = 1;
    // fallthrough
  case 1:
    while (left > 0) {
      dx_str2hashbuf(p, left, in, 8, uns);
      dx_half_md4(buf, in);
      left -= 32;
      p += 32;
    }
    hash = buf[1];
    break;
  case 5: // tea sin signo
    uns = 1;
    // fallthrough
  case 2:
    while (left > 0) {
      dx_str2hashbuf(p, left, in, 4, uns);
      dx_tea(buf, in);
      left -= 16;
      p += 16;
    }
    hash = buf[0];
    break;
  default:
    return -1;
  }
  hash &= ~1u;
  if (hash == (0x7fffffffu << 1))
    hash = (0x7fffffffu - 1) << 1;
  *out = hash;
  return 0;
}

// Busca por el índice htree. 1 = encontrado, 0 = no está (según el índice),
// -1 = el índice no se puede usar (se hace el escaneo lineal), -EIO.
static int ext2_dx_find(ext2_fs_t *fs, const ext2_inode_t *di, uint64_t dsize,
                        const char *name, size_t nlen, uint32_t *ino_out) {
  uint64_t nblocks = (dsize + fs->bs - 1) / fs->bs;
  uint32_t pblk;
  if (ext2_bmap(fs, di, 0, &pblk) != 0 || pblk == 0)
    return -1;
  bc_buf_t *b = ext2_map_get(fs, pblk);
  if (!b)
    return -EIO;
  const uint8_t *root = bc_data(b);
  // "." (12 B) y ".." (resto del bloque), luego dx_root_info en el byte 24.
  uint16_t dot_rl, dd_rl;
  memcpy(&dot_rl, root + 4, 2);
  memcpy(&dd_rl, root + 12 + 4, 2);
  uint8_t ver = root[24 + 4], ilen = root[24 + 5], levels = root[24 + 6];
  if (dot_rl != 12 || dd_rl != fs->bs - 12 || ilen != 8 || levels > 3 ||
      root[24 + 7] != 0 /* unused_flags: sin DX_FLAG_* conocidos */) {
    bc_put(b);
    return -1;
  }
  uint32_t hash;
  if (dx_hash(fs, ver, name, (int)nlen, &hash) != 0) {
    bc_put(b);
    return -1;
  }
  uint32_t resumed_hash = hash;
  (void)resumed_hash;
  // Descenso: `blk` = datos del nodo actual; `cnt` de entradas en `ents`.
  const uint8_t *node = root;
  uint32_t eoff = 32; // countlimit en 32; entradas desde ahí
  uint32_t leaf_lblk = 0, next_hash = 0xFFFFFFFFu;
  bc_buf_t *cur = b;
  for (int lvl = 0;; lvl++) {
    uint16_t limit, count;
    memcpy(&limit, node + eoff, 2);
    memcpy(&count, node + eoff + 2, 2);
    uint32_t maxent = (fs->bs - eoff) / 8;
    if (count == 0 || count > limit || limit > maxent) {
      bc_put(cur);
      return -1;
    }
    // Último índice i >= 0 con hash(i) <= hash (la entrada 0 no lleva hash).
    uint32_t lo = 1, hi = count; // búsqueda binaria en [1, count)
    while (lo < hi) {
      uint32_t m = lo + (hi - lo) / 2;
      uint32_t h;
      memcpy(&h, node + eoff + 8 * m, 4);
      if (h > hash)
        hi = m;
      else
        lo = m + 1;
    }
    uint32_t at = lo - 1;
    uint32_t bl;
    memcpy(&bl, node + eoff + 8 * at + 4, 4);
    bl &= 0x0fffffffu;
    if (at + 1 < count)
      memcpy(&next_hash, node + eoff + 8 * (at + 1), 4);
    else
      next_hash = 0xFFFFFFFFu;
    bc_put(cur);
    cur = NULL;
    if (bl >= nblocks)
      return -1;
    if (lvl == levels) {
      leaf_lblk = bl;
      break;
    }
    uint32_t ipb;
    if (ext2_bmap(fs, di, bl, &ipb) != 0 || ipb == 0)
      return -1;
    cur = ext2_map_get(fs, ipb);
    if (!cur)
      return -EIO;
    node = bc_data(cur);
    // Nodo interior: dirent falso (inodo 0, rec_len = bloque), countlimit en 8.
    uint32_t fino;
    uint16_t frl;
    memcpy(&fino, node, 4);
    memcpy(&frl, node + 4, 2);
    if (fino != 0 || frl != fs->bs) {
      bc_put(cur);
      return -1;
    }
    eoff = 8;
  }
  fs->dx_walks++;
  int rc = ext2_blk_search(fs, di, leaf_lblk, name, nlen, ino_out);
  if (rc != 0)
    return rc; // 1 o error
  // Colisiones: si la entrada siguiente continúa el mismo hash (bit 0 = 1) el
  // nombre puede estar en el bloque siguiente. (El hash de continuación del
  // padre no se recupera aquí: caso rarísimo, se resuelve con escaneo lineal.)
  if (next_hash != 0xFFFFFFFFu && (next_hash & 1) && (next_hash & ~1u) == hash)
    return -1;
  return 0;
}

// Busca `name` en el directorio. 0 y *ino_out, -ENOENT, o -EIO.
static int ext2_dir_find(ext2_fs_t *fs, const ext2_inode_t *di, uint64_t dsize,
                         const char *name, size_t nlen, uint32_t *ino_out) {
  if (fs->dx_ok && (di->i_flags & EXT2_INDEX_FL) && dsize >= 2ull * fs->bs) {
    int r = ext2_dx_find(fs, di, dsize, name, nlen, ino_out);
    if (r == 1) {
      fs->dx_hits++;
      return 0;
    }
    if (r == -EIO || ext2_missed(fs))
      return -EIO;
    if (r == 0) {
      // Contraste de seguridad: los primeros negativos de cada montaje se
      // comprueban con el escaneo lineal. Si alguna vez discrepan, el hash no
      // coincide con el del disco y el índice se deja de usar en este FS.
      if (fs->dx_neg_checked >= 256)
        return -ENOENT;
      uint64_t nb = (dsize + fs->bs - 1) / fs->bs;
      for (uint64_t l = 0; l < nb; l++) {
        int rc = ext2_blk_search(fs, di, l, name, nlen, ino_out);
        if (rc == 1) {
          LOG_WARN("[EXT2] %s: el hash htree no coincide con el del disco: "
                   "índice desactivado (se usa escaneo lineal)",
                   fs->bdev->name);
          fs->dx_ok = 0;
          return 0;
        }
        if (rc < 0)
          return rc;
      }
      fs->dx_neg_checked++;
      return -ENOENT;
    }
    // r == -1: cae al escaneo lineal
  }
  uint64_t nblocks = (dsize + fs->bs - 1) / fs->bs;
  for (uint64_t l = 0; l < nblocks; l++) {
    int rc = ext2_blk_search(fs, di, l, name, nlen, ino_out);
    if (rc == 1)
      return 0;
    if (rc < 0)
      return rc;
  }
  return -ENOENT;
}


// Indice en memoria de un directorio: hash del nombre -> posicion de su entrada.
// Se construye con un recorrido al usarlo por primera vez y se mantiene al dia,
// asi que es exacto: lo que no esta en el, no existe. Las entradas no se mueven
// al insertar ni al borrar (los huecos se funden con la anterior), con lo que una
// posicion vale hasta que se borra su nombre. Vive lo que viva el inodo.
struct ext2_didx {
  uint32_t h;
  uint32_t pos; // desplazamiento en el directorio / 4, + 1; 0 = libre
};
#define EXT2_DX_MAX (1u << 20)          // entradas por directorio
#define EXT2_DX_BYTES (32u << 20)       // memoria total
#define EXT2_DX_COLD_BLOCKS 64u         // htree mayores: primero por el del disco

static uint32_t ext2_didx_hash(const char *n, size_t nl) {
  uint64_t h = nl * 0x9E3779B97F4A7C15ULL;
  while (nl >= 8) {
    uint64_t v;
    memcpy(&v, n, 8);
    h = (h ^ v) * 0x9FB21C651E98DF25ULL;
    h ^= h >> 32;
    n += 8;
    nl -= 8;
  }
  uint64_t v = 0;
  for (size_t i = 0; i < nl; i++)
    v |= (uint64_t)(uint8_t)n[i] << (i * 8);
  h = (h ^ v) * 0x9FB21C651E98DF25ULL;
  return (uint32_t)(h ^ (h >> 32));
}

static void ext2_didx_drop(ext2_fs_t *fs, ext2_ino_t *dp) {
  if (!dp->dx)
    return;
  fs->dx_bytes -= dp->dx_cap * sizeof(struct ext2_didx);
  kfree(dp->dx);
  dp->dx = NULL;
  dp->dx_n = dp->dx_cap = 0;
}

static void didx_place(struct ext2_didx *t, uint32_t cap, uint32_t h, uint32_t pos) {
  uint32_t i = h & (cap - 1);
  while (t[i].pos)
    i = (i + 1) & (cap - 1);
  t[i].h = h;
  t[i].pos = pos;
}

static int ext2_didx_resize(ext2_fs_t *fs, ext2_ino_t *dp, uint32_t cap) {
  size_t sz = cap * sizeof(struct ext2_didx);
  if (cap / 4 * 3 > EXT2_DX_MAX || fs->dx_bytes + sz > EXT2_DX_BYTES)
    return -ENOMEM;
  struct ext2_didx *t = kzalloc(sz);
  if (!t)
    return -ENOMEM;
  for (uint32_t i = 0; i < dp->dx_cap; i++)
    if (dp->dx[i].pos)
      didx_place(t, cap, dp->dx[i].h, dp->dx[i].pos);
  uint32_t n = dp->dx_n;
  ext2_didx_drop(fs, dp);
  dp->dx = t;
  dp->dx_n = n;
  dp->dx_cap = cap;
  fs->dx_bytes += sz;
  return 0;
}

static int ext2_didx_add(ext2_fs_t *fs, ext2_ino_t *dp, const char *name,
                         size_t nl, uint64_t off) {
  if (dp->dx_n + 1 > dp->dx_cap / 4 * 3 &&
      ext2_didx_resize(fs, dp, dp->dx_cap ? dp->dx_cap * 2 : 32) != 0) {
    ext2_didx_drop(fs, dp);
    return -ENOMEM;
  }
  didx_place(dp->dx, dp->dx_cap, ext2_didx_hash(name, nl), (uint32_t)(off / 4) + 1);
  dp->dx_n++;
  return 0;
}

static void ext2_didx_del(ext2_ino_t *dp, const char *name, size_t nl,
                          uint64_t off) {
  if (!dp->dx)
    return;
  uint32_t mask = dp->dx_cap - 1, i = ext2_didx_hash(name, nl) & mask;
  uint32_t pos = (uint32_t)(off / 4) + 1;
  while (dp->dx[i].pos != pos) {
    if (!dp->dx[i].pos)
      return;
    i = (i + 1) & mask;
  }
  // Se cierra el hueco moviendo las que se desplazaron por el.
  for (uint32_t j = i;;) {
    j = (j + 1) & mask;
    if (!dp->dx[j].pos)
      break;
    uint32_t home = dp->dx[j].h & mask;
    if (((j - home) & mask) >= ((j - i) & mask)) {
      dp->dx[i] = dp->dx[j];
      i = j;
    }
  }
  dp->dx[i].pos = 0;
  dp->dx_n--;
}

static void ext2_prefetch(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lb, uint64_t n);
static int ext2_prefetch_collect(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lb,
                                 uint64_t n, struct ext2_run *out, int max,
                                 uint64_t *next);

static int ext2_didx_build(ext2_fs_t *fs, ext2_ino_t *dp) {
  uint64_t nblocks = (dp->size + fs->bs - 1) / fs->bs;
  if (nblocks * fs->bs / 4 >= UINT32_MAX)
    return -EFBIG;
  if (nblocks > 1) {
    if (fs->map_miss) { // quien llama lo lee sin el cerrojo y repite
      struct ext2_run r;
      if (ext2_prefetch_collect(fs, dp, 0, nblocks, &r, 1, NULL) > 0) {
        *fs->map_miss = r.pblk;
        fs->miss_run = r.run;
      }
      if (ext2_missed(fs))
        return -EIO;
    } else {
      ext2_prefetch(fs, dp, 0, nblocks);
    }
  }
  uint32_t cap = 32;
  while (cap < nblocks * fs->bs / 64 && cap < EXT2_DX_MAX)
    cap *= 2;
  int rc = ext2_didx_resize(fs, dp, cap);
  for (uint64_t l = 0; rc == 0 && l < nblocks; l++) {
    uint32_t pblk;
    rc = ext2_imap(fs, dp, l, &pblk);
    if (rc != 0 || pblk == 0)
      continue;
    bc_buf_t *b = ext2_map_get(fs, pblk);
    if (!b) {
      rc = -EIO;
      break;
    }
    const uint8_t *blk = bc_data(b);
    for (uint32_t off = 0; rc == 0 && off < fs->bs;) {
      uint16_t rl;
      uint32_t ino;
      uint8_t nl;
      if (!ext2_dirent_ok(fs, blk, off, &rl, &ino, &nl)) {
        rc = -EIO; // la busqueda lineal lo dira con detalle
        break;
      }
      if (ino)
        rc = ext2_didx_add(fs, dp, (const char *)blk + off + 8, nl, l * fs->bs + off);
      off += rl;
    }
    bc_put(b);
  }
  if (rc != 0) {
    ext2_didx_drop(fs, dp);
    if (!ext2_missed(fs))
      dp->dx_cold = 255; // no se reintenta
  }
  return rc;
}

// Posicion e inodo de `name` por el indice (que debe existir).
static int ext2_didx_find(ext2_fs_t *fs, ext2_ino_t *dp, const char *name,
                          size_t nl, uint64_t *pos, uint32_t *ino_out) {
  uint32_t mask = dp->dx_cap - 1, h = ext2_didx_hash(name, nl);
  for (uint32_t i = h & mask; dp->dx[i].pos; i = (i + 1) & mask) {
    if (dp->dx[i].h != h)
      continue;
    uint64_t at = (uint64_t)(dp->dx[i].pos - 1) * 4;
    uint32_t off = (uint32_t)(at % fs->bs), pblk, ino;
    int rc = ext2_imap(fs, dp, at / fs->bs, &pblk);
    if (rc != 0 || pblk == 0)
      return -EIO;
    bc_buf_t *b = ext2_map_get(fs, pblk);
    if (!b)
      return -EIO;
    const uint8_t *blk = bc_data(b);
    uint16_t rl;
    uint8_t enl;
    int hit = ext2_dirent_ok(fs, blk, off, &rl, &ino, &enl) && ino && enl == nl &&
              memcmp(blk + off + 8, name, nl) == 0;
    bc_put(b);
    if (hit) {
      if (ino > fs->inodes_count)
        return -EIO;
      *ino_out = ino;
      *pos = at;
      return 0;
    }
  }
  return -ENOENT;
}

static int ext2_dir_lookup(ext2_fs_t *fs, ext2_ino_t *dp, const char *name,
                           size_t nlen, uint32_t *ino_out) {
  if (!dp->dx) {
    // Un htree enorme y frio: unas cuantas busquedas por el indice del disco
    // antes de leerlo entero.
    int cold = fs->dx_ok && (dp->di.i_flags & EXT2_INDEX_FL) &&
               dp->size > (uint64_t)EXT2_DX_COLD_BLOCKS * fs->bs && dp->dx_cold < 16;
    if (cold || dp->dx_cold == 255 || ext2_didx_build(fs, dp) != 0) {
      if (ext2_missed(fs))
        return -EIO;
      int rc = ext2_dir_find(fs, &dp->di, dp->size, name, nlen, ino_out);
      if (cold && !ext2_missed(fs))
        dp->dx_cold++;
      return rc;
    }
  }
  uint64_t pos;
  return ext2_didx_find(fs, dp, name, nlen, &pos, ino_out);
}

// ---------------------------------------------------------------------------
// E2: base de escritura (superbloque, bitmaps, inodos en memoria)
// ---------------------------------------------------------------------------
static inline uint32_t ext2_now(void) { return (uint32_t)rtc_get_epoch(); }
static inline int bit_test(const uint8_t *m, uint32_t i) {
  return (m[i >> 3] >> (i & 7)) & 1;
}
static inline void bit_set(uint8_t *m, uint32_t i) { m[i >> 3] |= 1u << (i & 7); }
static inline void bit_clr(uint8_t *m, uint32_t i) {
  m[i >> 3] &= (uint8_t)~(1u << (i & 7));
}
// Primer bit a 0 en [from, nbits) o UINT32_MAX.
static uint32_t bit_find_zero(const uint8_t *m, uint32_t from, uint32_t nbits) {
  if (from >= nbits)
    return UINT32_MAX;
  const uint64_t *w = (const uint64_t *)(const void *)m;
  uint32_t i = from / 64;
  uint64_t v = ~w[i] & (~0ULL << (from & 63));
  while (!v) {
    if (++i * 64 >= nbits)
      return UINT32_MAX;
    v = ~w[i];
  }
  uint32_t bit = i * 64 + (uint32_t)__builtin_ctzll(v);
  return bit < nbits ? bit : UINT32_MAX;
}

// Como bit_find_zero, sin contar tampoco los que estan en `busy` (o NULL).
static uint32_t bit_find_free(const uint8_t *m, const uint8_t *busy,
                              uint32_t from, uint32_t nbits) {
  if (!busy)
    return bit_find_zero(m, from, nbits);
  const uint64_t *w = (const uint64_t *)(const void *)m;
  const uint64_t *u = (const uint64_t *)(const void *)busy;
  if (from >= nbits)
    return UINT32_MAX;
  uint32_t i = from / 64;
  uint64_t v = ~(w[i] | u[i]) & (~0ULL << (from & 63));
  while (!v) {
    if (++i * 64 >= nbits)
      return UINT32_MAX;
    v = ~(w[i] | u[i]);
  }
  uint32_t bit = i * 64 + (uint32_t)__builtin_ctzll(v);
  return bit < nbits ? bit : UINT32_MAX;
}

static uint32_t ext2_group_first(const ext2_fs_t *fs, uint32_t g) {
  return fs->first_data_block + g * fs->blocks_per_group;
}
static uint32_t ext2_group_nblocks(const ext2_fs_t *fs, uint32_t g) {
  uint32_t first = ext2_group_first(fs, g);
  uint32_t left = fs->blocks_count - first;
  return left < fs->blocks_per_group ? left : fs->blocks_per_group;
}

// Estructuras incoherentes: el siguiente arranque tiene que hacer un e2fsck
// completo (ERROR_FS, como ext4_error de Linux). Se sigue trabajando.
static void ext2_mark_error(ext2_fs_t *fs) {
  if (fs->s_state & EXT2_STATE_ERROR)
    return;
  fs->s_state |= EXT2_STATE_ERROR;
  fs->err_new = 1; // lo guarda ext2_begin_write o el siguiente cambio de estado
}

// Escribe el superbloque (contadores, estado) en la bcache. `clean`: desmontado
// limpio.
static int ext2_sb_store(ext2_fs_t *fs, int clean) {
  // Sin journal, sucio = sin VALID_FS y hay que comprobarlo entero. Con journal basta
  // reproducirlo: VALID_FS se conserva, como en Linux. Antes se quitaba y cada apagado
  // brusco (o lo que se escribiera tras el ultimo sync) costaba un e2fsck completo en
  // el arranque: decenas de segundos en un disco duro.
  uint16_t state = (uint16_t)fs->s_state;
  if (clean)
    state |= EXT2_STATE_VALID;
  else if (!fs->jn)
    state &= (uint16_t)~EXT2_STATE_VALID;
  fs->err_new = 0;
  uint32_t blk = 1024 / fs->bs, off = 1024 % fs->bs;
  bc_buf_t *b = bc_get(fs->bdev, blk, fs->bs);
  if (!b)
    return -EIO;
  ext2_sb_t sb;
  uint8_t *d = bc_data(b);
  memcpy(&sb, d + off, sizeof(sb));
  sb.s_free_blocks_count = fs->free_blocks;
  sb.s_free_inodes_count = fs->free_inodes;
  sb.s_state = state;
  if (fs->jn) { // con el journal activo, sucio = needs_recovery
    if (clean)
      sb.s_feature_incompat &= ~EXT2_FEATURE_INCOMPAT_RECOVER;
    else
      sb.s_feature_incompat |= EXT2_FEATURE_INCOMPAT_RECOVER;
  }
  sb.s_wtime = ext2_now();
  if (fs->mnt_pending) {
    fs->mnt_pending = 0;
    sb.s_mnt_count++;
    sb.s_mtime = sb.s_wtime;
  }
  if (sb.s_rev_level == 1)
    sb.s_feature_ro_compat = fs->ro_compat;
  memcpy(d + off, &sb, sizeof(sb));
  if (fs->csum) {
    uint32_t c = ext4_crc32c(~0u, d + off, 1020);
    memcpy(d + off + 1020, &c, 4);
  }
  bc_mark_dirty(b);
  bc_put(b);
  return 0;
}

// Superbloque a disco ya (con la barrera): se usa para pasar a "sucio" antes
// de la primera escritura y a "limpio" al sincronizar.
static int ext2_sb_commit(ext2_fs_t *fs, int clean) {
  int idle = bc_fs_idle(fs->bdev, 1); // siempre se llama entre dos operaciones
  int rc = ext2_sb_store(fs, clean);
  if (rc == 0)
    rc = bc_commit_dev(fs->bdev);
  // needs_recovery tiene que estar en el propio superbloque, no solo en el log: es
  // lo que hace que alguien mire el log tras un corte.
  if (rc == 0 && !clean && fs->jn)
    rc = bc_checkpoint(fs->bdev);
  if (rc == 0)
    fs->disk_clean = clean;
  bc_fs_idle(fs->bdev, idle);
  return rc;
}

static void ext2_rsv_drop_all(ext2_fs_t *fs);

// Antes de cualquier cambio: el FS debe ser escribible y el disco marcado
// como sucio (con barrera) por si cae la corriente a mitad.
static uint32_t ext2_jnl_cap(const ext2_fs_t *fs);
static uint32_t ext2_jnl_room(const ext2_fs_t *fs);
static void ext2_commit_frees(ext2_fs_t *fs);
static void ext2_kick_flushd(void);
enum { KICK_ALL = 1, KICK_DATA = 2 }; // volcado completo / solo datos ordenados
static void ext2_kick_flushd_for(int what);
// Con tantos datos nuevos sin escribir se adelanta su volcado: cualquier fsync del
// disco los tiene que esperar (salen antes que los metadatos que los apuntan).
#define EXT2_ORD_KICK 1024u
// ext2.burst=1 (solo pruebas de cortes): deja juntar mucho mas antes de volcar.
static int g_burst;
// Con tantos metadatos sucios hay que confirmar antes de seguir ensuciando.
static uint32_t ext2_jnl_high(const ext2_fs_t *fs) {
  uint32_t cap = ext2_jnl_cap(fs);
  return g_burst ? ext2_jnl_room(fs) / 2 : cap - cap / 4;
}
// Punto entre dos operaciones: todo lo sucio cuenta algo coherente. Aqui, y no en otro
// sitio, puede cerrarse la transaccion con fs->lock tomado. `blocks`: cuantos bloques
// puede pedir la operacion que empieza.
static int ext2_begin_write_n(ext2_fs_t *fs, uint64_t blocks) {
  if (!fs->rw)
    return -EROFS;
  int idle = bc_fs_idle(fs->bdev, 1), rc = 0;
  if (fs->jn) { // que una transacción nunca desborde el journal
    uint32_t high = ext2_jnl_high(fs), d = bc_dirty_meta(fs->bdev);
    if (d > high)
      rc = bc_commit_dev(fs->bdev);
    else if (d > high / 2 && !g_burst)
      ext2_kick_flushd(); // que lo haga el hilo, sin parar a nadie
    // Quedan pocos bloques sin contar los recien liberados: recuperarlos aqui, entre
    // dos operaciones, y no a mitad de una (la partiria en dos transacciones).
    // Casi lleno: primero se sueltan las reservas, que tambien cuentan como busy.
    if (fs->nbusy && fs->free_blocks < fs->nbusy + blocks + fs->nbusy)
      ext2_rsv_drop_all(fs);
    uint32_t real = fs->free_blocks > fs->nbusy ? fs->free_blocks - fs->nbusy : 0;
    if (rc == 0 && fs->nbusy && (fs->nbusy >= real || real < blocks))
      ext2_commit_frees(fs);
    if (rc != 0)
      rc = -EIO; // no ensuciar mas de lo que cabe
  }
  if (rc == 0 && fs->disk_clean) {
    rc = ext2_sb_commit(fs, 0);
    if (rc != 0) {
      LOG_ERR("[EXT2] %s: no se pudo marcar el FS como sucio (%d)",
              fs->bdev->name, rc);
      fs->rw = 0;
      rc = -EIO;
    }
  }
  if (rc == 0 && fs->err_new)
    (void)ext2_sb_store(fs, 0);
  bc_fs_idle(fs->bdev, idle);
  return rc;
}
static int ext2_begin_write(ext2_fs_t *fs) { return ext2_begin_write_n(fs, 64); }

// Los descriptores (contadores y crc de los dos bitmaps, 8 KiB de crc) se ponen al
// dia una sola vez por volcado: ext2_gd_flush() corre justo antes de cada retrato
// de los metadatos (bc_set_fs). Quien cambia un grupo ensucia tambien su bitmap,
// asi que siempre habra volcado.
static void ext2_gd_write(ext2_fs_t *fs, uint32_t g) {
  if (fs->groups[g].gd_dirty)
    return;
  fs->groups[g].gd_dirty = 1;
  if (fs->gd_ndirty < sizeof(fs->gd_list) / 4)
    fs->gd_list[fs->gd_ndirty] = g;
  fs->gd_ndirty++;
}

static int ext2_gd_store(ext2_fs_t *fs, uint32_t g) {
  uint32_t per = fs->bs / fs->gdsz;
  bc_buf_t *b = bc_get(fs->bdev, fs->first_data_block + 1 + g / per, fs->bs);
  if (!b)
    return -EIO;
  uint8_t *p = (uint8_t *)bc_data(b) + (g % per) * fs->gdsz;
  ext2_gd_t gd;
  memcpy(&gd, p, sizeof(gd));
  gd.bg_free_blocks_count = (uint16_t)fs->groups[g].free_blocks;
  gd.bg_free_inodes_count = (uint16_t)fs->groups[g].free_inodes;
  gd.bg_used_dirs_count = (uint16_t)fs->groups[g].used_dirs;
  memcpy(p, &gd, sizeof(gd));
  if (fs->gdsz >= 64) { // mitades altas de los contadores
    uint16_t hb = (uint16_t)(fs->groups[g].free_blocks >> 16);
    uint16_t hi = (uint16_t)(fs->groups[g].free_inodes >> 16);
    uint16_t hd = (uint16_t)(fs->groups[g].used_dirs >> 16);
    memcpy(p + 0x2C, &hb, 2);
    memcpy(p + 0x2E, &hi, 2);
    memcpy(p + 0x30, &hd, 2);
  }
  if (fs->csum) {
    ext2_group_t *gr = &fs->groups[g];
    uint16_t v16 = gr->flags;
    memcpy(p + 0x12, &v16, 2);
    v16 = (uint16_t)gr->itable_unused;
    memcpy(p + 0x1C, &v16, 2);
    if (fs->gdsz >= 64) {
      v16 = (uint16_t)(gr->itable_unused >> 16);
      memcpy(p + 0x32, &v16, 2);
    }
    for (int k = 0; k < 2; k++) {
      uint32_t bm = k ? gr->inode_bitmap : gr->block_bitmap;
      if (!bm)
        continue;
      bc_buf_t *bb = bc_get(fs->bdev, bm, fs->bs);
      if (!bb)
        continue;
      uint32_t c = ext4_crc32c(fs->csum_seed, bc_data(bb),
                               (k ? fs->inodes_per_group : fs->blocks_per_group) / 8);
      bc_put(bb);
      uint16_t lo = (uint16_t)c, hi = (uint16_t)(c >> 16);
      memcpy(p + (k ? 0x1A : 0x18), &lo, 2);
      if (fs->gdsz >= 64)
        memcpy(p + (k ? 0x3A : 0x38), &hi, 2);
    }
    memset(p + 0x1E, 0, 2);
    uint32_t c = ext4_crc32c(fs->csum_seed, &g, 4);
    c = ext4_crc32c(c, p, fs->gdsz);
    uint16_t c16 = (uint16_t)c;
    memcpy(p + 0x1E, &c16, 2);
  }
  bc_mark_dirty(b);
  bc_put(b);
  return 0;
}

static void ext2_gd_flush(void *arg) {
  ext2_fs_t *fs = arg;
  uint32_t n = fs->gd_ndirty;
  if (!n)
    return;
  int all = n > sizeof(fs->gd_list) / 4;
  uint32_t end = all ? fs->ngroups : n;
  fs->gd_ndirty = 0;
  for (uint32_t i = 0; i < end; i++) {
    uint32_t g = all ? i : fs->gd_list[i];
    if (!fs->groups[g].gd_dirty)
      continue;
    fs->groups[g].gd_dirty = 0;
    if (ext2_gd_store(fs, g) != 0)
      ext2_gd_write(fs, g);
  }
}

static int ext2_inode_slot(const ext2_fs_t *fs, uint32_t ino, uint64_t *blk,
                           uint32_t *off) {
  if (ino == 0 || ino > fs->inodes_count)
    return -EINVAL;
  uint32_t grp = (ino - 1) / fs->inodes_per_group;
  uint32_t idx = (ino - 1) % fs->inodes_per_group;
  if (grp >= fs->ngroups || fs->groups[grp].inode_table == 0)
    return -EIO;
  uint64_t byte = (uint64_t)idx * fs->inode_size;
  *blk = (uint64_t)fs->groups[grp].inode_table + byte / fs->bs;
  *off = (uint32_t)(byte % fs->bs);
  if (*blk >= fs->blocks_count || *off + fs->inode_size > fs->bs)
    return -EIO;
  return 0;
}

// Escribe los 128 bytes base del inodo (la parte extendida no se toca).
// zero_rest: pone a cero toda la ranura antes (inodo recién asignado).
static int ext2_write_inode(ext2_fs_t *fs, uint32_t ino, const ext2_inode_t *di,
                            int zero_rest) {
  uint64_t blk;
  uint32_t off;
  int rc = ext2_inode_slot(fs, ino, &blk, &off);
  if (rc != 0)
    return rc;
  bc_buf_t *b = bc_get(fs->bdev, blk, fs->bs);
  if (!b)
    return -EIO;
  uint8_t *d = (uint8_t *)bc_data(b) + off;
  if (zero_rest)
    memset(d, 0, fs->inode_size);
  memcpy(d, di, sizeof(*di));
  if (fs->csum && fs->inode_size >= 160) {
    uint16_t extra;
    memcpy(&extra, d + 0x80, 2);
    int has_hi = extra >= 4;
    memset(d + 0x7C, 0, 2);
    if (has_hi)
      memset(d + 0x82, 0, 2);
    uint32_t gen;
    memcpy(&gen, d + 0x64, 4);
    uint32_t c = ext4_crc32c(fs->csum_seed, &ino, 4);
    c = ext4_crc32c(c, &gen, 4);
    c = ext4_crc32c(c, d, fs->inode_size);
    uint16_t lo = (uint16_t)c, hi = (uint16_t)(c >> 16);
    memcpy(d + 0x7C, &lo, 2);
    if (has_hi)
      memcpy(d + 0x82, &hi, 2);
  }
  bc_mark_dirty(b);
  bc_put(b);
  return 0;
}

static void ext2_set_size(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t sz) {
  ip->size = sz;
  ip->di.i_size = (uint32_t)sz;
  if ((ip->di.i_mode & S_IFMT) == S_IFREG &&
      (fs->ro_compat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE))
    ip->di.i_size_high = (uint32_t)(sz >> 32);
}

static inline int ext2_ip_flush(ext2_fs_t *fs, ext2_ino_t *ip) {
  return ext2_write_inode(fs, ip->ino, &ip->di, 0);
}

static void ext2_blocks_add(ext2_fs_t *fs, ext2_ino_t *ip, int nblk) {
  uint32_t u = (fs->bs >> 9) * (uint32_t)(nblk > 0 ? nblk : -nblk);
  if (nblk > 0)
    ip->di.i_blocks += u;
  else
    ip->di.i_blocks = ip->di.i_blocks > u ? ip->di.i_blocks - u : 0;
}

// ---------------------------------------------------------------------------
// Bloques
// ---------------------------------------------------------------------------
static int ext2_blk_is_meta(const ext2_fs_t *fs, uint32_t g, uint32_t blk) {
  const ext2_group_t *gr = &fs->groups[g];
  return blk == gr->block_bitmap || blk == gr->inode_bitmap ||
         (blk >= gr->inode_table && blk < gr->inode_table + fs->itable_blocks);
}

static void ext2_commit_frees(ext2_fs_t *fs);
static void ext2_pg_sync_all(ext2_fs_t *fs);

static int ext2_alloc_block_try(ext2_fs_t *fs, uint32_t goal, uint32_t *out) {
  process_t *p = process_current();
  if (fs->free_blocks == 0 ||
      (fs->free_blocks <= fs->r_blocks_count && p && p->euid != 0))
    return -ENOSPC;
  uint32_t g0 = 0, gbit = 0;
  if (goal >= fs->first_data_block && goal < fs->blocks_count) {
    g0 = (goal - fs->first_data_block) / fs->blocks_per_group;
    gbit = (goal - fs->first_data_block) % fs->blocks_per_group;
  }
  for (uint32_t n = 0; n < fs->ngroups; n++) {
    uint32_t g = (g0 + n) % fs->ngroups;
    ext2_group_t *gr = &fs->groups[g];
    if (gr->free_blocks <= gr->nbusy || gr->block_bitmap == 0)
      continue;
    uint32_t first = ext2_group_first(fs, g), nbits = ext2_group_nblocks(fs, g);
    bc_buf_t *b = bc_get(fs->bdev, gr->block_bitmap, fs->bs);
    if (!b)
      return -EIO;
    uint8_t *m = bc_data(b);
    uint32_t from = (n == 0) ? gbit : 0;
    uint32_t bit = bit_find_free(m, gr->busy, from, nbits);
    if (bit == UINT32_MAX && from > 0)
      bit = bit_find_free(m, gr->busy, 0, from);
    if (bit != UINT32_MAX && ext2_blk_is_meta(fs, g, first + bit)) {
      ext2_mark_error(fs);
      LOG_WARN("[EXT2] %s: bitmap de bloques incoherente (grupo %u): bloque de "
               "metadatos libre", fs->bdev->name, g);
      bit = UINT32_MAX;
    }
    if (bit == UINT32_MAX) {
      bc_put(b);
      ext2_mark_error(fs);
      LOG_WARN("[EXT2] %s: grupo %u dice tener bloques libres pero su bitmap "
               "está lleno", fs->bdev->name, g);
      gr->free_blocks = 0;
      continue;
    }
    bit_set(m, bit);
    bc_mark_dirty(b);
    bc_put(b);
    gr->free_blocks--;
    fs->free_blocks--;
    ext2_gd_write(fs, g);
    *out = first + bit;
    return 0;
  }
  return -ENOSPC;
}

static void ext2_free_block_now(ext2_fs_t *fs, uint32_t blk, uint32_t n) {
  if (blk < fs->first_data_block || blk >= fs->blocks_count ||
      n > fs->blocks_count - blk) {
    ext2_mark_error(fs);
    LOG_WARN("[EXT2] %s: liberar bloque fuera de rango (%u)", fs->bdev->name,
             blk);
    return;
  }
  while (n) {
    uint32_t g = (blk - fs->first_data_block) / fs->blocks_per_group;
    uint32_t bit = (blk - fs->first_data_block) % fs->blocks_per_group;
    uint32_t cnt = fs->blocks_per_group - bit < n ? fs->blocks_per_group - bit : n;
    ext2_group_t *gr = &fs->groups[g];
    bc_buf_t *b = gr->block_bitmap ? bc_get(fs->bdev, gr->block_bitmap, fs->bs) : NULL;
    if (b) {
      uint8_t *m = bc_data(b);
      uint32_t done = 0;
      for (uint32_t i = 0; i < cnt; i++) {
        if (ext2_blk_is_meta(fs, g, blk + i))
          continue;
        if (!bit_test(m, bit + i)) {
          ext2_mark_error(fs);
          LOG_WARN("[EXT2] %s: doble liberación del bloque %u", fs->bdev->name,
                   blk + i);
          continue;
        }
        bit_clr(m, bit + i);
        done++;
      }
      if (done)
        bc_mark_dirty(b);
      bc_put(b);
      if (done) {
        gr->free_blocks += done;
        fs->free_blocks += done;
        ext2_gd_write(fs, g);
      }
    }
    blk += cnt;
    n -= cnt;
  }
}

static int ext2_pend_push(uint32_t **arr, uint32_t *n, uint32_t *cap,
                          uint32_t v) {
  if (*n == *cap) {
    uint32_t nc = *cap ? *cap * 2 : 256;
    uint32_t *na = krealloc(*arr, (size_t)nc * 4);
    if (!na)
      return -ENOMEM;
    *arr = na;
    *cap = nc;
  }
  (*arr)[(*n)++] = v;
  return 0;
}

// Reserva `busy` en los grupos de [blk, blk+n) y apunta (o borra) sus bloques.
#define EXT2_RUN_BUSY 0x80000000u // en ext2_run.run: ya esta libre en el bitmap
static int ext2_busy_mark(ext2_fs_t *fs, uint32_t blk, uint32_t n, int on) {
  if (blk < fs->first_data_block || blk >= fs->blocks_count ||
      n > fs->blocks_count - blk)
    return -EINVAL;
  uint32_t g0 = (blk - fs->first_data_block) / fs->blocks_per_group;
  uint32_t g1 = (blk + n - 1 - fs->first_data_block) / fs->blocks_per_group;
  for (uint32_t g = g0; on && g <= g1; g++)
    if (!fs->groups[g].busy && !(fs->groups[g].busy = kzalloc(fs->bs)))
      return -ENOMEM;
  for (; n; n--, blk++) {
    ext2_group_t *gr = &fs->groups[(blk - fs->first_data_block) / fs->blocks_per_group];
    uint32_t bit = (blk - fs->first_data_block) % fs->blocks_per_group;
    if (!gr->busy || !!bit_test(gr->busy, bit) == !!on)
      continue;
    if (on) {
      bit_set(gr->busy, bit);
      gr->nbusy++;
      fs->nbusy++;
    } else {
      bit_clr(gr->busy, bit);
      fs->nbusy--;
      if (--gr->nbusy == 0) {
        kfree(gr->busy);
        gr->busy = NULL;
      }
    }
  }
  return 0;
}

// Liberar. Con journal, el bitmap se cambia ya, en la transaccion en curso; sin
// el, los bits siguen ocupados. En los dos casos nadie recibe el bloque hasta la
// próxima barrera (ext2_reap_pend).
static void ext2_free_blocks(ext2_fs_t *fs, uint32_t blk, uint32_t n) {
  uint32_t fl = 0;
  if (fs->jn && ext2_busy_mark(fs, blk, n, 1) == 0) {
    ext2_free_block_now(fs, blk, n);
    fl = EXT2_RUN_BUSY;
  }
  if (fs->npend_blk > fs->pend_keep) {
    struct ext2_run *l = &fs->pend_blk[fs->npend_blk - 1];
    uint32_t lr = l->run & ~EXT2_RUN_BUSY;
    if ((l->run & EXT2_RUN_BUSY) == fl) {
      if (l->pblk + lr == blk) {
        l->run += n;
        return;
      }
      if (blk + n == l->pblk) {
        l->pblk = blk;
        l->run += n;
        return;
      }
    }
  }
  if (fs->npend_blk == fs->cap_blk) {
    uint32_t nc = fs->cap_blk ? fs->cap_blk * 2 : 128;
    struct ext2_run *na = krealloc(fs->pend_blk, (size_t)nc * sizeof(*na));
    if (!na) {
      // sin memoria para apuntarlo: se libera ya
      if (fl)
        ext2_busy_mark(fs, blk, n, 0);
      else
        ext2_free_block_now(fs, blk, n);
      return;
    }
    fs->pend_blk = na;
    fs->cap_blk = nc;
  }
  fs->pend_blk[fs->npend_blk++] = (struct ext2_run){blk, n | fl};
}
static void ext2_free_block(ext2_fs_t *fs, uint32_t blk) {
  ext2_free_blocks(fs, blk, 1);
}

// Asignar; si no hay sitio pero hay liberaciones pendientes, se fuerza la
// barrera para recuperarlas y se reintenta.
static int ext2_alloc_block(ext2_fs_t *fs, uint32_t goal, uint32_t *out) {
  int rc = ext2_alloc_block_try(fs, goal, out);
  // Con journal no: cerraria la transaccion a mitad de la operacion. Lo liberado se
  // recupera antes de empezarla (ext2_begin_write_n).
  if (rc == -ENOSPC && fs->npend_blk && !fs->jn) {
    ext2_commit_frees(fs);
    rc = ext2_alloc_block_try(fs, goal, out);
  }
  return rc;
}

// Bloque nuevo a ceros (datos o indirecto) ya sucio en la bcache.
// `create` de los bmap_create: que se espera del bloque nuevo.
#define EXT2_NEW_META 1 // directorio o indices: a ceros, por el journal
#define EXT2_NEW_DATA 2 // datos: a ceros
#define EXT2_NEW_RAW 3  // datos: sin tocar, quien llama lo rellena entero
static int ext2_block_init(ext2_fs_t *fs, uint32_t blk, uint32_t *out, int kind);
static int ext2_new_block(ext2_fs_t *fs, uint32_t goal, uint32_t *out, int kind) {
  uint32_t blk;
  int rc = ext2_alloc_block(fs, goal, &blk);
  if (rc != 0)
    return rc;
  return ext2_block_init(fs, blk, out, kind);
}

static int ext2_block_init(ext2_fs_t *fs, uint32_t blk, uint32_t *out, int kind) {
  if (kind == EXT2_NEW_RAW) {
    *out = blk;
    return 0;
  }
  bc_buf_t *b = bc_get_new(fs->bdev, blk, fs->bs);
  if (!b) {
    ext2_free_block_now(fs, blk, 1);
    return -EIO;
  }
  if (kind == EXT2_NEW_META)
    bc_mark_dirty(b);
  else
    bc_mark_dirty_data(b);
  bc_put(b);
  *out = blk;
  return 0;
}

static int ext2_new_zero_block(ext2_fs_t *fs, uint32_t goal, uint32_t *out) {
  return ext2_new_block(fs, goal, out, EXT2_NEW_META);
}

// ---------- reserva de ventana por fichero ----------
// Asignando de uno en uno, dos ficheros que se escriben a la vez (ostree al
// instalar un Flatpak) quedan entrelazados en trozos de 16 KiB, y en un disco
// duro cada trozo es un salto. Como ext3/ext4, cada fichero que crece se queda
// con los bloques libres que siguen al suyo; la ventana dobla con el tamano y
// lo que sobre se suelta al cerrar.
#define EXT2_RSV_MIN 4u
#define EXT2_RSV_MAX 2048u

static void ext2_rsv_drop(ext2_fs_t *fs, ext2_ino_t *ip) {
  if (ip->rsv_n)
    ext2_busy_mark(fs, ip->rsv_blk, ip->rsv_n, 0);
  ip->rsv_n = 0;
}

static void ext2_rsv_drop_all(ext2_fs_t *fs) {
  for (ext2_ino_t *ip = fs->icache; ip; ip = ip->next)
    ext2_rsv_drop(fs, ip);
}

// Primer bit desde `from` con `want` libres seguidos (UINT32_MAX: no hay).
static uint32_t bit_find_run(const uint8_t *m, const uint8_t *busy,
                             uint32_t from, uint32_t nbits, uint32_t want) {
  uint32_t bit = bit_find_free(m, busy, from, nbits);
  while (bit != UINT32_MAX) {
    uint32_t n = 1;
    while (n < want && bit + n < nbits && !bit_test(m, bit + n) &&
           !(busy && bit_test(busy, bit + n)))
      n++;
    if (n == want)
      return bit;
    bit = bit_find_free(m, busy, bit + n, nbits);
  }
  return UINT32_MAX;
}

// `goal` movido a un hueco donde quepan `want` bloques, si su grupo lo tiene.
static uint32_t ext2_run_goal(ext2_fs_t *fs, uint32_t goal, uint32_t want) {
  if (goal < fs->first_data_block || goal >= fs->blocks_count)
    return goal;
  uint32_t g = (goal - fs->first_data_block) / fs->blocks_per_group;
  ext2_group_t *gr = &fs->groups[g];
  bc_buf_t *b = gr->block_bitmap ? bc_get(fs->bdev, gr->block_bitmap, fs->bs) : NULL;
  if (!b)
    return goal;
  uint32_t first = ext2_group_first(fs, g);
  uint32_t bit = bit_find_run(bc_data(b), gr->busy, goal - first,
                              ext2_group_nblocks(fs, g), want);
  bc_put(b);
  return bit == UINT32_MAX ? goal : first + bit;
}

static void ext2_rsv_fill(ext2_fs_t *fs, ext2_ino_t *ip, uint32_t after,
                          uint32_t want) {
  uint32_t g = (after - fs->first_data_block) / fs->blocks_per_group;
  ext2_group_t *gr = &fs->groups[g];
  bc_buf_t *b = gr->block_bitmap ? bc_get(fs->bdev, gr->block_bitmap, fs->bs) : NULL;
  if (!b)
    return;
  const uint8_t *m = bc_data(b);
  uint32_t first = ext2_group_first(fs, g), nbits = ext2_group_nblocks(fs, g);
  uint32_t from = after + 1 - first, n = 0;
  while (n < want && from + n < nbits && !bit_test(m, from + n) &&
         !(gr->busy && bit_test(gr->busy, from + n)) &&
         !ext2_blk_is_meta(fs, g, first + from + n))
    n++;
  bc_put(b);
  if (n && ext2_busy_mark(fs, first + from, n, 1) == 0) {
    ip->rsv_blk = first + from;
    ip->rsv_n = n;
  }
}

// El primer bloque de la ventana pasa a ser del fichero.
static int ext2_rsv_take(ext2_fs_t *fs, ext2_ino_t *ip, uint32_t *out) {
  process_t *p = process_current();
  if (fs->free_blocks == 0 ||
      (fs->free_blocks <= fs->r_blocks_count && p && p->euid != 0))
    return -ENOSPC;
  uint32_t blk = ip->rsv_blk;
  uint32_t g = (blk - fs->first_data_block) / fs->blocks_per_group;
  ext2_group_t *gr = &fs->groups[g];
  bc_buf_t *b = bc_get(fs->bdev, gr->block_bitmap, fs->bs);
  if (!b)
    return -EIO;
  bit_set(bc_data(b), (blk - fs->first_data_block) % fs->blocks_per_group);
  bc_mark_dirty(b);
  bc_put(b);
  ext2_busy_mark(fs, blk, 1, 0);
  ip->rsv_blk++;
  ip->rsv_n--;
  gr->free_blocks--;
  fs->free_blocks--;
  ext2_gd_write(fs, g);
  *out = blk;
  return 0;
}

static uint32_t ext2_ip_goal(const ext2_fs_t *fs, const ext2_ino_t *ip);

// Bloque nuevo para un inodo (datos o sus indirectos), ya preparado segun `kind`.
static int ext2_alloc_for(ext2_fs_t *fs, ext2_ino_t *ip, uint32_t *out, int kind) {
  int file = (ip->di.i_mode & 0xF000) == 0x8000;
  uint32_t blk, have = ip->di.i_blocks / (fs->bs / 512);
  uint32_t want = have < EXT2_RSV_MIN ? EXT2_RSV_MIN
                  : have > EXT2_RSV_MAX ? EXT2_RSV_MAX : have;
  int rc;
  if (ip->rsv_n) {
    rc = ext2_rsv_take(fs, ip, &blk);
  } else {
    uint32_t goal = ext2_ip_goal(fs, ip);
    // Un fichero que ya es grande no se mete en huecos pequenos.
    if (file && have >= 16)
      goal = ext2_run_goal(fs, goal, want < 64 ? want : 64);
    rc = ext2_alloc_block(fs, goal, &blk);
    if (rc == -ENOSPC) { // lo libre puede estar reservado por otros
      ext2_rsv_drop_all(fs);
      rc = ext2_alloc_block(fs, goal, &blk);
    }
  }
  if (rc != 0)
    return rc;
  if (file && !ip->rsv_n)
    ext2_rsv_fill(fs, ip, blk, want);
  return ext2_block_init(fs, blk, out, kind);
}

// ---------------------------------------------------------------------------
// Inodos: asignar / liberar / caché
// ---------------------------------------------------------------------------
static int ext2_alloc_inode_try(ext2_fs_t *fs, uint32_t parent_ino, int is_dir,
                                uint32_t *out) {
  if (fs->free_inodes == 0)
    return -ENOSPC;
  uint32_t g0 = 0;
  if (parent_ino >= 1 && parent_ino <= fs->inodes_count)
    g0 = (parent_ino - 1) / fs->inodes_per_group;
  uint32_t avg_i = fs->free_inodes / fs->ngroups;
  uint32_t avg_b = fs->free_blocks / fs->ngroups;
  for (int pass = 0; pass < 2; pass++) {
    for (uint32_t n = 0; n < fs->ngroups; n++) {
      uint32_t g = (g0 + n) % fs->ngroups;
      ext2_group_t *gr = &fs->groups[g];
      if (gr->free_inodes == 0 || gr->inode_bitmap == 0 || gr->inode_table == 0)
        continue;
      // Directorios: preferir grupos con espacio de sobra (los reparte).
      if (is_dir && pass == 0 &&
          (gr->free_inodes < avg_i || gr->free_blocks < avg_b))
        continue;
      uint32_t nbits = fs->inodes_per_group;
      if ((uint64_t)(g + 1) * fs->inodes_per_group > fs->inodes_count)
        nbits = fs->inodes_count - g * fs->inodes_per_group;
      bc_buf_t *b = bc_get(fs->bdev, gr->inode_bitmap, fs->bs);
      if (!b)
        return -EIO;
      uint8_t *m = bc_data(b);
      uint32_t from = 0, bit;
      for (;;) {
        bit = bit_find_zero(m, from, nbits);
        if (bit == UINT32_MAX)
          break;
        if (g * fs->inodes_per_group + bit + 1 < fs->first_ino) {
          from = bit + 1; // inodos reservados
          continue;
        }
        break;
      }
      if (bit == UINT32_MAX) {
        bc_put(b);
        gr->free_inodes = 0;
        continue;
      }
      bit_set(m, bit);
      bc_mark_dirty(b);
      bc_put(b);
      if (fs->csum) {
        uint32_t top = bit + 1;
        if (top > fs->inodes_per_group - gr->itable_unused)
          gr->itable_unused = fs->inodes_per_group - top;
        gr->flags &= (uint16_t)~1u;
      }
      gr->free_inodes--;
      fs->free_inodes--;
      if (is_dir)
        gr->used_dirs++;
      ext2_gd_write(fs, g);
      *out = g * fs->inodes_per_group + bit + 1;
      return 0;
    }
  }
  return -ENOSPC;
}

static void ext2_free_inode_now(ext2_fs_t *fs, uint32_t ino, int is_dir) {
  if (ino < fs->first_ino || ino > fs->inodes_count)
    return;
  uint32_t g = (ino - 1) / fs->inodes_per_group;
  uint32_t bit = (ino - 1) % fs->inodes_per_group;
  ext2_group_t *gr = &fs->groups[g];
  if (gr->inode_bitmap == 0)
    return;
  bc_buf_t *b = bc_get(fs->bdev, gr->inode_bitmap, fs->bs);
  if (!b)
    return;
  uint8_t *m = bc_data(b);
  if (!bit_test(m, bit)) {
    bc_put(b);
    ext2_mark_error(fs);
    LOG_WARN("[EXT2] %s: doble liberación del inodo %u", fs->bdev->name, ino);
    return;
  }
  bit_clr(m, bit);
  bc_mark_dirty(b);
  bc_put(b);
  gr->free_inodes++;
  fs->free_inodes++;
  if (is_dir && gr->used_dirs > 0)
    gr->used_dirs--;
  ext2_gd_write(fs, g);
}

static void ext2_free_inode(ext2_fs_t *fs, uint32_t ino, int is_dir) {
  // Todo lo de un inodo es metadato: con journal su numero puede volver a usarse en
  // la misma transaccion.
  if (fs->jn ||
      ext2_pend_push(&fs->pend_ino, &fs->npend_ino, &fs->cap_ino,
                     ino | (is_dir ? 0x80000000u : 0)) != 0)
    ext2_free_inode_now(fs, ino, is_dir);
}

static int ext2_alloc_inode(ext2_fs_t *fs, uint32_t parent_ino, int is_dir,
                            uint32_t *out) {
  int rc = ext2_alloc_inode_try(fs, parent_ino, is_dir, out);
  if (rc == -ENOSPC && fs->npend_ino && !fs->jn) {
    ext2_commit_frees(fs);
    rc = ext2_alloc_inode_try(fs, parent_ino, is_dir, out);
  }
  return rc;
}

// Libera de verdad los primeros `nb` tramos y `ni` inodos diferidos.
static void ext2_reap_pend(ext2_fs_t *fs, uint32_t nb, uint32_t ni) {
  for (uint32_t i = 0; i < nb; i++) {
    struct ext2_run r = fs->pend_blk[i];
    if (r.run & EXT2_RUN_BUSY)
      ext2_busy_mark(fs, r.pblk, r.run & ~EXT2_RUN_BUSY, 0);
    else
      ext2_free_block_now(fs, r.pblk, r.run);
  }
  for (uint32_t i = 0; i < ni; i++)
    ext2_free_inode_now(fs, fs->pend_ino[i] & 0x7fffffffu,
                        (fs->pend_ino[i] & 0x80000000u) != 0);
  fs->npend_blk -= nb;
  fs->npend_ino -= ni;
  if (fs->npend_blk)
    memmove(fs->pend_blk, fs->pend_blk + nb, fs->npend_blk * sizeof(*fs->pend_blk));
  if (fs->npend_ino)
    memmove(fs->pend_ino, fs->pend_ino + ni, (size_t)fs->npend_ino * 4);
  fs->pend_keep = 0;
  fs->pend_gen++;
}

// Barrera + liberación real de lo diferido. Con fs->lock tomado.
static int ext2_frees_logged(ext2_fs_t *fs, uint32_t nb);
static void ext2_commit_frees(ext2_fs_t *fs) {
  if (!fs->npend_blk && !fs->npend_ino)
    return;
  if (bc_commit_dev(fs->bdev) != 0 || // inodos/directorios ya en disco
      // y nada en el log que los reescriba
      (ext2_frees_logged(fs, fs->npend_blk) && bc_checkpoint(fs->bdev) != 0))
    return;                         // si falla, se reintenta más tarde
  // Una lectura en marcha puede estar copiando estos bloques.
  for (int i = 0; i < 1000 && __atomic_load_n(&fs->rd_inflight, __ATOMIC_ACQUIRE); i++)
    sched_yield();
  ext2_reap_pend(fs, fs->npend_blk, fs->npend_ino);
}

// Lo mismo sin tener fs->lock durante la E/S. Devuelve el resultado del volcado.
// `all`: con todos los datos (sync); si no, solo los que piden los metadatos.
static int ext2_flush_unlocked(ext2_fs_t *fs, int all) {
  mutex_lock(&fs->lock);
  uint32_t nb = 0, ni = 0, gen = 0;
  if (fs->rw) {
    ext2_pg_sync_all(fs);
    nb = fs->pend_keep = fs->npend_blk;
    ni = fs->npend_ino;
    gen = fs->pend_gen;
  }
  mutex_unlock(&fs->lock);
  int rc = all ? bc_sync_dev(fs->bdev) : bc_commit_dev(fs->bdev);
  int logged = 0;
  if (nb && rc == 0) {
    mutex_lock(&fs->lock);
    logged = fs->pend_gen == gen && ext2_frees_logged(fs, nb);
    mutex_unlock(&fs->lock);
  }
  if ((nb || ni) && rc == 0 && (!logged || bc_checkpoint(fs->bdev) == 0)) {
    mutex_lock(&fs->lock);
    if (fs->rw && fs->pend_gen == gen &&
        !__atomic_load_n(&fs->rd_inflight, __ATOMIC_ACQUIRE))
      ext2_reap_pend(fs, nb, ni);
    mutex_unlock(&fs->lock);
  }
  return rc;
}

// Un inodo tiene punteros a bloques en i_block[]? (no: dispositivos, FIFOs,
// sockets ni symlinks rápidos).
static int ext2_has_blocks(const ext2_fs_t *fs, const ext2_inode_t *di) {
  uint16_t t = di->i_mode & S_IFMT;
  if (t == S_IFREG || t == S_IFDIR)
    return 1;
  if (t == S_IFLNK) {
    int ea = di->i_file_acl ? (int)(fs->bs >> 9) : 0;
    return (int)di->i_blocks - ea != 0;
  }
  return 0;
}

// Maneja el camino de indirección de `lblk`: devuelve la profundidad 0..3 y
// rellena idx[0] (ranura de i_block) e idx[1..d] (índices en cada bloque), o -1
// si está más allá del máximo direccionable.
static int ext2_path(const ext2_fs_t *fs, uint64_t lblk, uint32_t idx[4]) {
  uint64_t apb = fs->bs / 4;
  if (lblk < EXT2_NDIR_BLOCKS) {
    idx[0] = (uint32_t)lblk;
    return 0;
  }
  lblk -= EXT2_NDIR_BLOCKS;
  if (lblk < apb) {
    idx[0] = EXT2_IND_BLOCK;
    idx[1] = (uint32_t)lblk;
    return 1;
  }
  lblk -= apb;
  if (lblk < apb * apb) {
    idx[0] = EXT2_DIND_BLOCK;
    idx[1] = (uint32_t)(lblk / apb);
    idx[2] = (uint32_t)(lblk % apb);
    return 2;
  }
  lblk -= apb * apb;
  if (lblk < apb * apb * apb) {
    idx[0] = EXT2_TIND_BLOCK;
    idx[1] = (uint32_t)(lblk / (apb * apb));
    idx[2] = (uint32_t)((lblk / apb) % apb);
    idx[3] = (uint32_t)(lblk % apb);
    return 3;
  }
  return -1;
}

static uint32_t ext2_ip_goal(const ext2_fs_t *fs, const ext2_ino_t *ip) {
  if (ip->goal)
    return ip->goal + 1;
  uint32_t g = (ip->ino - 1) / fs->inodes_per_group;
  return ext2_group_first(fs, g);
}

// Bloque físico del lógico `lblk`; si `create`, lo asigna (y los indirectos
// que falten). *out = 0 si es un hueco y !create. Modifica ip->di: el
// llamante debe volcar el inodo (ext2_ip_flush).
static int ext4_bmap_create(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lblk, int create,
                            uint32_t *out, int *fresh);
static int ext2_bmap_create(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lblk,
                            int create, uint32_t *out, int *fresh) {
  *fresh = 0;
  uint32_t run;
  if (lblk - ip->ce_l < ip->ce_n)
    return ext2_map(fs, ip, lblk, out, &run);
  if (ip->di.i_flags & EXT4_EXTENTS_FL)
    return ext4_bmap_create(fs, ip, lblk, create, out, fresh);
  uint32_t idx[4];
  int d = ext2_path(fs, lblk, idx);
  if (d < 0)
    return -EFBIG;
  uint32_t *slot = (uint32_t *)(void *)&ip->di.i_block[idx[0]];
  uint32_t ptr = *slot;
  bc_buf_t *parent = NULL;
  int rc = 0;
  for (int level = 0;; level++) {
    if (ptr == 0) {
      if (!create) {
        *out = 0;
        goto done;
      }
      uint32_t nb;
      rc = ext2_alloc_for(fs, ip, &nb, level == d ? create : EXT2_NEW_META);
      if (rc != 0)
        goto done;
      *fresh = level == d;
      ext2_blocks_add(fs, ip, 1);
      ip->goal = nb;
      *slot = nb;
      if (parent)
        bc_mark_dirty(parent);
      ptr = nb;
    }
    if (level == d)
      break;
    if (ptr < fs->first_data_block || ptr >= fs->blocks_count) {
      rc = -EIO;
      goto done;
    }
    bc_buf_t *b = bc_get(fs->bdev, ptr, fs->bs);
    if (!b) {
      rc = -EIO;
      goto done;
    }
    if (parent)
      bc_put(parent);
    parent = b;
    slot = (uint32_t *)bc_data(b) + idx[level + 1];
    ptr = *slot;
  }
  if (ptr != 0 && (ptr < fs->first_data_block || ptr >= fs->blocks_count)) {
    rc = -EIO;
    goto done;
  }
  *out = ptr;
done:
  if (parent)
    bc_put(parent);
  return rc;
}


// ---------------------------------------------------------------------------
// E9.2: escritura en ficheros con extents (árbol de profundidad 0 o 1)
// ---------------------------------------------------------------------------
#define E4_HDR 12u
static inline uint16_t e4_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t e4_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline void e4_set16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static inline void e4_set32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
#define E4_ENT(n, i) ((n) + E4_HDR + (size_t)(i) * 12)
#define E4_ENTRIES(n) e4_u16((n) + 2)
#define E4_MAXE(n) e4_u16((n) + 4)
#define E4_DEPTH(n) e4_u16((n) + 6)
// extent: eb(4) len(2) hi(2) lo(4). índice: eb(4) leaf_lo(4) leaf_hi(2) pad(2)
#define E4_LEN(e) ((uint32_t)e4_u16((e) + 4))
static inline uint32_t e4_nblk(const uint8_t *e) {
  uint32_t l = E4_LEN(e);
  return l > 32768 ? l - 32768 : l;
}
static inline int e4_unwritten(const uint8_t *e) { return E4_LEN(e) > 32768; }

static int e4_node_ok(const ext2_fs_t *fs, const uint8_t *n, size_t nbytes) {
  (void)fs;
  return e4_u16(n) == EXT4_EXT_MAGIC && E4_ENTRIES(n) <= E4_MAXE(n) &&
         E4_HDR + (size_t)E4_MAXE(n) * 12 <= nbytes && E4_DEPTH(n) <= 5;
}

// Marca sucio un bloque de extents recalculando su checksum (tail tras los maxe).
static void e4_leaf_dirty(ext2_fs_t *fs, ext2_ino_t *ip, bc_buf_t *b) {
  uint8_t *n = bc_data(b);
  if (fs->csum) {
    size_t off = E4_HDR + (size_t)E4_MAXE(n) * 12;
    if (off + 4 <= fs->bs) {
      uint32_t c = ext4_crc32c(fs->csum_seed, &ip->ino, 4);
      c = ext4_crc32c(c, &ip->di.i_generation, 4);
      c = ext4_crc32c(c, n, off);
      memcpy(n + off, &c, 4);
    }
  }
  bc_mark_dirty(b);
}

// Libera `n` bloques desde `pb`.
static void e4_free_run(ext2_fs_t *fs, ext2_ino_t *ip, uint32_t pb, uint32_t n) {
  if (pb < fs->first_data_block || pb >= fs->blocks_count)
    return;
  if (n > fs->blocks_count - pb)
    n = fs->blocks_count - pb;
  ext2_free_blocks(fs, pb, n);
  ext2_blocks_add(fs, ip, -(int)n);
}

// Recorta las hojas de `n` dejando solo los bloques lógicos < keep. Devuelve
// cuántas entradas quedan.
static uint16_t e4_trim_leaf(ext2_fs_t *fs, ext2_ino_t *ip, uint8_t *n,
                             uint64_t keep, int *changed) {
  uint16_t ne = E4_ENTRIES(n);
  while (ne > 0) {
    uint8_t *e = E4_ENT(n, ne - 1);
    uint32_t eb = e4_u32(e), cnt = e4_nblk(e), lo = e4_u32(e + 8);
    if (e4_u16(e + 6) != 0)
      break; // bloque físico > 2^32: no lo tocamos
    if (eb >= keep) {
      e4_free_run(fs, ip, lo, cnt);
      ne--;
      *changed = 1;
      continue;
    }
    if ((uint64_t)eb + cnt > keep) {
      uint32_t nl = (uint32_t)(keep - eb);
      e4_free_run(fs, ip, lo + nl, cnt - nl);
      e4_set16(e + 4, (uint16_t)(e4_unwritten(e) ? 32768 + nl : nl));
      *changed = 1;
    }
    break;
  }
  e4_set16(n + 2, ne);
  return ne;
}

static void e4_write_hdr(uint8_t *n, uint16_t entries, uint16_t maxe, uint16_t depth) {
  e4_set16(n, EXT4_EXT_MAGIC);
  e4_set16(n + 2, entries);
  e4_set16(n + 4, maxe);
  e4_set16(n + 6, depth);
  e4_set32(n + 8, 0);
}

// Un único extent (lblk 0, 1 bloque) en la raíz vacía del inodo.
static void e4_first_extent(ext2_inode_t *di, uint32_t pb) {
  uint8_t *root = (uint8_t *)di->i_block;
  e4_set16(root + 2, 1);
  uint8_t *e = E4_ENT(root, 0);
  e4_set32(e, 0);
  e4_set16(e + 4, 1);
  e4_set16(e + 6, 0);
  e4_set32(e + 8, pb);
}

// Recorta recursivamente el nodo `node` (de profundidad `depth`) dejando solo
// los bloques lógicos < keep. Libera los nodos hijos que quedan vacíos.
// Devuelve las entradas que quedan; *changed = 1 si tocó algo.
static uint16_t e4_trim_node(ext2_fs_t *fs, ext2_ino_t *ip, uint8_t *node, int depth,
                             uint64_t keep, int *changed) {
  if (depth == 0)
    return e4_trim_leaf(fs, ip, node, keep, changed);
  uint16_t ne = E4_ENTRIES(node);
  while (ne > 0) {
    uint8_t *ie = E4_ENT(node, ne - 1);
    uint32_t child = e4_u32(ie + 4);
    if (e4_u16(ie + 8) != 0 || child < fs->first_data_block || child >= fs->blocks_count)
      break;
    bc_buf_t *b = bc_get(fs->bdev, child, fs->bs);
    if (!b)
      break;
    uint8_t *cn = bc_data(b);
    if (!e4_node_ok(fs, cn, fs->bs) || E4_DEPTH(cn) != depth - 1) {
      bc_put(b);
      break;
    }
    int cch = 0;
    uint16_t left = e4_trim_node(fs, ip, cn, depth - 1, keep, &cch);
    if (cch)
      e4_leaf_dirty(fs, ip, b);
    bc_put(b);
    if (left > 0)
      break; // quedan extents < keep aquí: los hermanos anteriores no cambian
    ext2_free_block(fs, child);
    ext2_blocks_add(fs, ip, -1);
    ne--;
    *changed = 1;
  }
  e4_set16(node + 2, ne);
  return ne;
}

static void ext4_trunc_blocks(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t keep) {
  uint8_t *root = (uint8_t *)ip->di.i_block;
  if (!e4_node_ok(fs, root, sizeof(ip->di.i_block))) {
    ext2_mark_error(fs);
    LOG_WARN("[EXT2] %s: árbol de extents inválido en ino %u", fs->bdev->name, ip->ino);
    return;
  }
  int ch = 0;
  uint16_t left = e4_trim_node(fs, ip, root, E4_DEPTH(root), keep, &ch);
  if (left == 0)
    e4_set16(root + 6, 0); // árbol vacío: vuelve a profundidad 0
  ip->goal = 0;
  ext2_rsv_drop(fs, ip);
}

// --- camino raíz -> hoja -------------------------------------------------
typedef struct {
  uint8_t *node[6];
  bc_buf_t *buf[6]; // NULL en el nivel 0 (raíz, dentro del inodo)
  int idx[6];       // entrada elegida en cada nivel (-1: ninguna <= lblk, solo en la hoja)
  int depth;
} e4path_t;

static void e4_path_put(e4path_t *p) {
  for (int i = 0; i <= p->depth && i < 6; i++)
    if (p->buf[i]) {
      bc_put(p->buf[i]);
      p->buf[i] = NULL;
    }
}

static int e4_find(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lblk, e4path_t *p) {
  memset(p, 0, sizeof(*p));
  uint8_t *node = (uint8_t *)ip->di.i_block;
  if (!e4_node_ok(fs, node, sizeof(ip->di.i_block)))
    return -EIO;
  p->depth = E4_DEPTH(node);
  for (int lv = 0; lv <= p->depth; lv++) {
    p->node[lv] = node;
    uint16_t ne = E4_ENTRIES(node);
    int lo = 0, hi = ne; // ultima entrada <= lblk
    while (lo < hi) {
      int m = (lo + hi) / 2;
      if (e4_u32(E4_ENT(node, m)) <= lblk)
        lo = m + 1;
      else
        hi = m;
    }
    int idx = lo - 1;
    if (lv == p->depth) {
      p->idx[lv] = idx;
      return 0;
    }
    if (ne == 0) {
      e4_path_put(p);
      return -EIO;
    }
    if (idx < 0)
      idx = 0;
    p->idx[lv] = idx;
    uint8_t *ie = E4_ENT(node, idx);
    uint32_t child = e4_u32(ie + 4);
    if (e4_u16(ie + 8) != 0 || child < fs->first_data_block || child >= fs->blocks_count) {
      p->depth = lv;
      e4_path_put(p);
      return -EIO;
    }
    bc_buf_t *b = bc_get(fs->bdev, child, fs->bs);
    if (!b) {
      p->depth = lv;
      e4_path_put(p);
      return -EIO;
    }
    node = bc_data(b);
    if (!e4_node_ok(fs, node, fs->bs) || E4_DEPTH(node) != p->depth - lv - 1) {
      bc_put(b);
      p->depth = lv;
      e4_path_put(p);
      return -EIO;
    }
    p->buf[lv + 1] = b;
  }
  return -EIO;
}

static void e4_dirty_level(ext2_fs_t *fs, ext2_ino_t *ip, e4path_t *p, int lv) {
  if (lv > 0)
    e4_leaf_dirty(fs, ip, p->buf[lv]);
}

// Parte el nodo del nivel `lv` (o, si es la raíz, la hace crecer). El padre debe
// tener hueco. Después hay que volver a buscar el camino.
static int e4_split(ext2_fs_t *fs, ext2_ino_t *ip, e4path_t *p, int lv) {
  uint8_t *node = p->node[lv];
  uint32_t nb;
  int rc = ext2_new_zero_block(fs, ext2_ip_goal(fs, ip), &nb);
  if (rc != 0)
    return rc;
  bc_buf_t *nbuf = bc_get_new(fs->bdev, nb, fs->bs);
  if (!nbuf) {
    ext2_free_block(fs, nb);
    return -EIO;
  }
  ext2_blocks_add(fs, ip, 1);
  uint8_t *nn = bc_data(nbuf);
  uint16_t cap = (uint16_t)((fs->bs - E4_HDR) / 12);
  uint16_t ne = E4_ENTRIES(node), depth = E4_DEPTH(node);
  memset(nn, 0, fs->bs);
  if (lv == 0) { // la raíz crece: todo su contenido pasa al bloque nuevo
    if (depth >= 4) {
      bc_put(nbuf);
      ext2_free_block(fs, nb);
      ext2_blocks_add(fs, ip, -1);
      return -EFBIG;
    }
    e4_write_hdr(nn, ne, cap, depth);
    memcpy(E4_ENT(nn, 0), E4_ENT(node, 0), (size_t)ne * 12);
    uint32_t first = ne ? e4_u32(E4_ENT(node, 0)) : 0;
    e4_write_hdr(node, 1, E4_MAXE(node), (uint16_t)(depth + 1));
    uint8_t *ie = E4_ENT(node, 0);
    memset(ie, 0, 12);
    e4_set32(ie, first);
    e4_set32(ie + 4, nb);
  } else { // nodo normal: la mitad alta va al bloque nuevo
    uint8_t *par = p->node[lv - 1];
    uint16_t pn = E4_ENTRIES(par);
    uint16_t half = ne / 2, cnt = ne - half;
    e4_write_hdr(nn, cnt, cap, depth);
    memcpy(E4_ENT(nn, 0), E4_ENT(node, half), (size_t)cnt * 12);
    e4_set16(node + 2, half);
    int at = p->idx[lv - 1] + 1;
    memmove(E4_ENT(par, at + 1), E4_ENT(par, at), (size_t)(pn - at) * 12);
    uint8_t *ie = E4_ENT(par, at);
    memset(ie, 0, 12);
    e4_set32(ie, e4_u32(E4_ENT(nn, 0)));
    e4_set32(ie + 4, nb);
    e4_set16(par + 2, pn + 1);
    e4_dirty_level(fs, ip, p, lv - 1);
    e4_dirty_level(fs, ip, p, lv);
  }
  e4_leaf_dirty(fs, ip, nbuf);
  bc_put(nbuf);
  return 0;
}

// Garantiza `need` entradas libres en la hoja que cubre `lblk`.
static int e4_ensure_room(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lblk, int need) {
  for (int round = 0; round < 12; round++) {
    e4path_t p;
    int rc = e4_find(fs, ip, lblk, &p);
    if (rc != 0)
      return rc;
    uint8_t *leaf = p.node[p.depth];
    if ((int)E4_MAXE(leaf) - (int)E4_ENTRIES(leaf) >= need) {
      e4_path_put(&p);
      return 0;
    }
    int lv = p.depth;
    while (lv > 0 && E4_ENTRIES(p.node[lv - 1]) >= E4_MAXE(p.node[lv - 1]))
      lv--;
    rc = e4_split(fs, ip, &p, lv);
    e4_path_put(&p);
    if (rc != 0)
      return rc;
  }
  return -ENOSPC;
}

// Si lblk cae dentro de un extent sin inicializar, lo parte y deja inicializado
// solo ese bloque (a ceros). *out = bloque físico. 0 si no estaba en uno.
static int e4_convert_unwritten(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lblk,
                                uint32_t *out, int *converted) {
  *converted = 0;
  e4path_t p;
  int rc = e4_find(fs, ip, lblk, &p);
  if (rc != 0)
    return rc;
  uint8_t *leaf = p.node[p.depth];
  int idx = p.idx[p.depth];
  if (idx < 0) {
    e4_path_put(&p);
    return 0;
  }
  uint8_t *e = E4_ENT(leaf, idx);
  uint32_t eb = e4_u32(e), n = e4_nblk(e);
  if (!e4_unwritten(e) || lblk - eb >= n) {
    e4_path_put(&p);
    return 0;
  }
  if (e4_u16(e + 6) != 0) {
    e4_path_put(&p);
    return -EIO;
  }
  uint32_t pb0 = e4_u32(e + 8);
  uint32_t n1 = (uint32_t)(lblk - eb), n3 = n - n1 - 1;
  int np = 1 + (n1 ? 1 : 0) + (n3 ? 1 : 0);
  if (np > 1) {
    e4_path_put(&p);
    rc = e4_ensure_room(fs, ip, lblk, np - 1);
    if (rc != 0)
      return rc;
    rc = e4_find(fs, ip, lblk, &p);
    if (rc != 0)
      return rc;
    leaf = p.node[p.depth];
    idx = p.idx[p.depth];
    e = E4_ENT(leaf, idx);
    uint16_t ne = E4_ENTRIES(leaf);
    memmove(E4_ENT(leaf, idx + np), E4_ENT(leaf, idx + 1), (size_t)(ne - idx - 1) * 12);
    e4_set16(leaf + 2, ne + np - 1);
  }
  struct { uint32_t eb, len, pb; } pc[3];
  int k = 0;
  if (n1) { pc[k].eb = eb; pc[k].len = 32768 + n1; pc[k++].pb = pb0; }
  pc[k].eb = (uint32_t)lblk; pc[k].len = 1; pc[k++].pb = pb0 + n1;
  if (n3) { pc[k].eb = (uint32_t)lblk + 1; pc[k].len = 32768 + n3; pc[k++].pb = pb0 + n1 + 1; }
  for (int i = 0; i < k; i++) {
    uint8_t *d = E4_ENT(leaf, idx + i);
    e4_set32(d, pc[i].eb);
    e4_set16(d + 4, (uint16_t)pc[i].len);
    e4_set16(d + 6, 0);
    e4_set32(d + 8, pc[i].pb);
  }
  e4_dirty_level(fs, ip, &p, p.depth);
  e4_path_put(&p);
  // el bloque pasa a leerse como datos: debe estar a ceros
  bc_buf_t *zb = bc_get_new(fs->bdev, pb0 + n1, fs->bs);
  if (!zb)
    return -EIO;
  memset(bc_data(zb), 0, fs->bs);
  bc_mark_dirty_data(zb);
  bc_put(zb);
  *out = pb0 + n1;
  *converted = 1;
  return 0;
}

// Inserta (lblk -> pb) de un bloque.
static int ext4_insert(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lblk, uint32_t pb) {
  for (int attempt = 0; attempt < 2; attempt++) {
    e4path_t p;
    int rc = e4_find(fs, ip, lblk, &p);
    if (rc != 0)
      return rc;
    int lv = p.depth;
    uint8_t *leaf = p.node[lv];
    int idx = p.idx[lv];
    uint16_t ne = E4_ENTRIES(leaf);
    if (idx >= 0) { // extender el extent anterior si es contiguo
      uint8_t *pe = E4_ENT(leaf, idx);
      uint32_t peb = e4_u32(pe), pl = E4_LEN(pe), plo = e4_u32(pe + 8);
      if (pl < 32768 && e4_u16(pe + 6) == 0 && (uint64_t)peb + pl == lblk &&
          plo + pl == pb) {
        e4_set16(pe + 4, (uint16_t)(pl + 1));
        e4_dirty_level(fs, ip, &p, lv);
        e4_path_put(&p);
        return 0;
      }
    }
    if (ne < E4_MAXE(leaf)) {
      int pos = idx + 1;
      memmove(E4_ENT(leaf, pos + 1), E4_ENT(leaf, pos), (size_t)(ne - pos) * 12);
      uint8_t *e = E4_ENT(leaf, pos);
      e4_set32(e, (uint32_t)lblk);
      e4_set16(e + 4, 1);
      e4_set16(e + 6, 0);
      e4_set32(e + 8, pb);
      e4_set16(leaf + 2, ne + 1);
      if (pos == 0) // nuevo primer extent: los índices de arriba deben cubrirlo
        for (int l = lv - 1; l >= 0; l--) {
          uint8_t *ie = E4_ENT(p.node[l], p.idx[l]);
          if (lblk < e4_u32(ie))
            e4_set32(ie, (uint32_t)lblk);
          e4_dirty_level(fs, ip, &p, l);
          if (p.idx[l] != 0)
            break;
        }
      e4_dirty_level(fs, ip, &p, lv);
      e4_path_put(&p);
      return 0;
    }
    e4_path_put(&p);
    rc = e4_ensure_room(fs, ip, lblk, 1);
    if (rc != 0)
      return rc;
  }
  return -ENOSPC;
}

static int ext4_bmap_create(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lblk, int create,
                            uint32_t *out, int *fresh) {
  uint32_t run;
  int rc = ext2_map(fs, ip, lblk, out, &run);
  if (rc != 0 || *out != 0 || !create)
    return rc;
  if (lblk > 0xFFFFFFFEULL)
    return -EFBIG;
  int conv = 0;
  rc = e4_convert_unwritten(fs, ip, lblk, out, &conv);
  if (rc != 0 || conv) {
    *fresh = conv; // cambia el arbol: hay que guardar el inodo
    return rc;
  }
  uint32_t nb;
  rc = ext2_alloc_for(fs, ip, &nb, create);
  if (rc != 0)
    return rc;
  rc = ext4_insert(fs, ip, lblk, nb);
  if (rc != 0) {
    ext2_free_block(fs, nb);
    return rc;
  }
  ext2_blocks_add(fs, ip, 1);
  ip->goal = nb;
  *out = nb;
  *fresh = 1;
  // Escribiendo al final: el tramo recordado crece con el fichero.
  if (ip->ce_n && lblk == ip->ce_l + ip->ce_n && nb == ip->ce_p + ip->ce_n)
    ip->ce_n++;
  return 0;
}

// Libera el subárbol colgado de *pp (profundidad `depth`), cuyo primer bloque
// lógico es `base`, conservando los bloques lógicos < keep. Devuelve 1 si el
// bloque apuntado por *pp se liberó (y *pp queda a 0).
static int ext2_free_tree(ext2_fs_t *fs, ext2_ino_t *ip, uint32_t *pp,
                          int depth, uint64_t base, uint64_t keep) {
  uint32_t ptr = *pp;
  if (!ptr)
    return 0;
  if (ptr < fs->first_data_block || ptr >= fs->blocks_count) {
    ext2_mark_error(fs);
    LOG_WARN("[EXT2] %s: inodo %u con puntero inválido %u (descartado)",
             fs->bdev->name, ip->ino, ptr);
    *pp = 0;
    return 0;
  }
  if (depth == 0) {
    if (base < keep)
      return 0;
    ext2_free_block(fs, ptr);
    ext2_blocks_add(fs, ip, -1);
    *pp = 0;
    return 1;
  }
  uint64_t apb = fs->bs / 4, child_span = 1;
  for (int i = 1; i < depth; i++)
    child_span *= apb;
  bc_buf_t *b = bc_get(fs->bdev, ptr, fs->bs);
  if (!b)
    return 0;
  uint32_t *e = bc_data(b);
  int any_left = 0, changed = 0;
  for (uint64_t i = 0; i < apb; i++) {
    if (!e[i])
      continue;
    uint64_t cbase = base + i * child_span;
    if (cbase + child_span <= keep) {
      any_left = 1;
      continue;
    }
    uint32_t v = e[i];
    ext2_free_tree(fs, ip, &v, depth - 1, cbase, keep);
    if (v != e[i]) {
      e[i] = v;
      changed = 1;
    }
    if (v)
      any_left = 1;
  }
  if (changed)
    bc_mark_dirty(b);
  bc_put(b);
  if (any_left)
    return 0;
  ext2_free_block(fs, ptr);
  ext2_blocks_add(fs, ip, -1);
  *pp = 0;
  return 1;
}

// Libera todos los bloques con índice lógico >= keep.
static void ext2_trunc_blocks(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t keep) {
  ip->ce_n = 0;
  if (!ext2_has_blocks(fs, &ip->di))
    return;
  if (ip->di.i_flags & EXT4_EXTENTS_FL) {
    ext4_trunc_blocks(fs, ip, keep);
    return;
  }
  for (uint32_t i = 0; i < EXT2_NDIR_BLOCKS; i++)
    ext2_free_tree(fs, ip, (uint32_t *)(void *)&ip->di.i_block[i], 0, i, keep);
  uint64_t apb = fs->bs / 4;
  ext2_free_tree(fs, ip, (uint32_t *)(void *)&ip->di.i_block[EXT2_IND_BLOCK], 1, EXT2_NDIR_BLOCKS,
                 keep);
  ext2_free_tree(fs, ip, (uint32_t *)(void *)&ip->di.i_block[EXT2_DIND_BLOCK], 2,
                 EXT2_NDIR_BLOCKS + apb, keep);
  ext2_free_tree(fs, ip, (uint32_t *)(void *)&ip->di.i_block[EXT2_TIND_BLOCK], 3,
                 EXT2_NDIR_BLOCKS + apb + apb * apb, keep);
  ip->goal = 0;
  ext2_rsv_drop(fs, ip);
}

// Libera el bloque de atributos extendidos (compartido: cuenta de referencias).
static void ext2_free_xattr(ext2_fs_t *fs, ext2_ino_t *ip) {
  uint32_t blk = ip->di.i_file_acl;
  if (!blk)
    return;
  if (blk >= fs->first_data_block && blk < fs->blocks_count) {
    bc_buf_t *b = bc_get(fs->bdev, blk, fs->bs);
    if (b) {
      uint32_t *h = bc_data(b); // h_magic, h_refcount
      if (h[0] == EXT2_XATTR_MAGIC && h[1] > 1) {
        h[1]--;
        if (fs->csum) { // h_checksum en +16: crc32c(seed, nº de bloque u64, bloque)
          uint64_t bn = blk;
          memset((uint8_t *)h + 16, 0, 4);
          uint32_t c = ext4_crc32c(fs->csum_seed, &bn, 8);
          c = ext4_crc32c(c, h, fs->bs);
          memcpy((uint8_t *)h + 16, &c, 4);
        }
        bc_mark_dirty(b);
        bc_put(b);
        goto out;
      }
      bc_put(b);
    }
    ext2_free_block(fs, blk);
    ext2_blocks_add(fs, ip, -1);
  }
out:
  ip->di.i_file_acl = 0;
}

// ---------------------------------------------------------------------------
// Lista de huérfanos en disco (s_last_orphan, rev 1): inodos ya sin enlaces
// pero aún abiertos. Si cae la luz, e2fsck los libera; en el kernel el FS
// sucio se monta solo lectura, así que la lista solo la usa el host.
// i_dtime del inodo guarda el siguiente de la cadena.
// ---------------------------------------------------------------------------
#define EXT2_SB_LAST_ORPHAN 232

static ext2_ino_t *ext2_iget(ext2_fs_t *fs, uint32_t ino);
static void ext2_iput(ext2_fs_t *fs, ext2_ino_t *ip);

static int ext2_sb_rd32(ext2_fs_t *fs, uint32_t off, uint32_t *v) {
  uint32_t pos = 1024 + off;
  bc_buf_t *b = bc_get(fs->bdev, pos / fs->bs, fs->bs);
  if (!b)
    return -EIO;
  memcpy(v, (uint8_t *)bc_data(b) + pos % fs->bs, 4);
  bc_put(b);
  return 0;
}
static int ext2_sb_wr32(ext2_fs_t *fs, uint32_t off, uint32_t v) {
  uint32_t pos = 1024 + off;
  bc_buf_t *b = bc_get(fs->bdev, pos / fs->bs, fs->bs);
  if (!b)
    return -EIO;
  uint8_t *d = (uint8_t *)bc_data(b) + 1024 % fs->bs;
  memcpy(d + off, &v, 4);
  if (fs->csum) { // sin esto, un corte con un huérfano pendiente deja el FS sin superbloque válido
    uint32_t c = ext4_crc32c(~0u, d, 1020);
    memcpy(d + 1020, &c, 4);
  }
  bc_mark_dirty(b);
  bc_put(b);
  return 0;
}

static void ext2_orphan_add(ext2_fs_t *fs, ext2_ino_t *ip) {
  uint32_t head;
  if (!fs->rev1 || ip->orphan || ext2_sb_rd32(fs, EXT2_SB_LAST_ORPHAN, &head) != 0)
    return;
  ip->di.i_dtime = head; // siguiente
  ext2_ip_flush(fs, ip); // primero el inodo, luego la cabeza
  if (ext2_sb_wr32(fs, EXT2_SB_LAST_ORPHAN, ip->ino) == 0)
    ip->orphan = 1;
}

static void ext2_orphan_del(ext2_fs_t *fs, ext2_ino_t *ip) {
  uint32_t head;
  if (!ip->orphan || ext2_sb_rd32(fs, EXT2_SB_LAST_ORPHAN, &head) != 0)
    return;
  if (head == ip->ino) {
    ext2_sb_wr32(fs, EXT2_SB_LAST_ORPHAN, ip->di.i_dtime);
  } else {
    for (uint32_t n = head, steps = 0; n && steps < fs->inodes_count; steps++) {
      ext2_ino_t *p = ext2_iget(fs, n);
      if (!p)
        break;
      if (p->di.i_dtime == ip->ino) {
        p->di.i_dtime = ip->di.i_dtime;
        ext2_ip_flush(fs, p);
        ext2_iput(fs, p);
        break;
      }
      n = p->di.i_dtime;
      ext2_iput(fs, p);
    }
  }
  ip->orphan = 0;
}

// Soltar un fichero enorme ensucia dos bitmaps por grupo: si eso no cabe en lo que
// deja libre ext2_begin_write, se acorta por pasos, cada uno coherente (los dos usos
// llaman aqui con lo demas de su operacion ya escrito). `gone`: ya no tiene nombre, y
// entre pasos tiene que constar como huerfano.
static int ext2_trunc_steps(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t keep, int gone) {
  const uint64_t step = 32768;
  uint64_t end = (ip->size + fs->bs - 1) / fs->bs;
  if (!fs->jn || fs->ngroups <= ext2_jnl_cap(fs) / 8 || end <= keep + step ||
      !ext2_has_blocks(fs, &ip->di))
    return 0;
  if (gone) {
    ext2_orphan_add(fs, ip);
    if (!ip->orphan)
      return 0;
  }
  int rc = 0;
  while (rc == 0 && end > keep + step) {
    end -= step;
    ext2_trunc_blocks(fs, ip, end);
    ext2_set_size(fs, ip, end * fs->bs);
    if (!gone)
      ip->di.i_mtime = ip->di.i_ctime = ext2_now();
    rc = ext2_ip_flush(fs, ip);
    if (rc == 0)
      rc = ext2_begin_write(fs);
  }
  return rc;
}

// El último nodo soltó un inodo sin enlaces: liberar bloques e inodo.
static void ext2_evict(ext2_fs_t *fs, ext2_ino_t *ip) {
  // A mitad de un unlink o rename no se puede cerrar la transaccion: quedaria en
  // disco un inodo sin enlaces ni en la lista de huerfanos. ext2_begin_write ya lo
  // llamo esa operacion, o ext2_node_close antes de venir aqui.
  if (!fs->rw || (fs->disk_clean && ext2_begin_write(fs) != 0))
    return;
  int is_dir = (ip->di.i_mode & S_IFMT) == S_IFDIR;
  ext2_trunc_steps(fs, ip, 0, 1);
  ext2_orphan_del(fs, ip);
  ext2_trunc_blocks(fs, ip, 0);
  ext2_free_xattr(fs, ip);
  ip->di.i_dtime = ext2_now();
  ext2_set_size(fs, ip, 0);
  ip->di.i_size_high = 0;
  ip->di.i_blocks = 0;
  ext2_ip_flush(fs, ip);
  ext2_free_inode(fs, ip->ino, is_dir);
}

#define EXT2_IHASH 4096u
#define EXT2_IDLE_MAX 8192u

static void ext2_ino_unlink(ext2_ino_t **head, ext2_ino_t **tail, ext2_ino_t *ip) {
  if (ip->prev)
    ip->prev->next = ip->next;
  else
    *head = ip->next;
  if (ip->next)
    ip->next->prev = ip->prev;
  else if (tail)
    *tail = ip->prev;
}
static void ext2_ino_link(ext2_ino_t **head, ext2_ino_t **tail, ext2_ino_t *ip) {
  ip->prev = NULL;
  ip->next = *head;
  if (*head)
    (*head)->prev = ip;
  else if (tail)
    *tail = ip;
  *head = ip;
}

// Olvida un inodo que ya no esta en ninguna lista.
static void ext2_ino_free(ext2_fs_t *fs, ext2_ino_t *ip) {
  for (ext2_ino_t **pp = &fs->ihash[ip->ino % EXT2_IHASH]; *pp; pp = &(*pp)->hnext)
    if (*pp == ip) {
      *pp = ip->hnext;
      break;
    }
  ext2_didx_drop(fs, ip);
  kfree(ip);
}

static void ext2_idle_trim(ext2_fs_t *fs, uint32_t max) {
  while (fs->nidle > max) {
    ext2_ino_t *ip = fs->idle_tail;
    ext2_ino_unlink(&fs->idle, &fs->idle_tail, ip);
    fs->nidle--;
    ext2_ino_free(fs, ip);
  }
}

static ext2_ino_t *ext2_iget(ext2_fs_t *fs, uint32_t ino) {
  if (!fs->ihash && !(fs->ihash = kzalloc(EXT2_IHASH * sizeof(*fs->ihash))))
    return NULL;
  for (ext2_ino_t *p = fs->ihash[ino % EXT2_IHASH]; p; p = p->hnext)
    if (p->ino == ino) {
      if (p->refs++ == 0) {
        ext2_ino_unlink(&fs->idle, &fs->idle_tail, p);
        fs->nidle--;
        ext2_ino_link(&fs->icache, NULL, p);
      }
      return p;
    }
  ext2_ino_t *ip = kzalloc(sizeof(*ip));
  if (!ip)
    return NULL;
  if (ext2_read_inode(fs, ino, &ip->di) != 0) {
    kfree(ip);
    return NULL;
  }
  ip->ino = ino;
  ip->refs = 1;
  ip->live = ip->di.i_links_count > 0;
  ip->size = ext2_file_size(fs, &ip->di);
  ip->hnext = fs->ihash[ino % EXT2_IHASH];
  fs->ihash[ino % EXT2_IHASH] = ip;
  ext2_ino_link(&fs->icache, NULL, ip);
  return ip;
}

// ---------------------------------------------------------------------------
// mmap(MAP_SHARED): páginas de 4 KiB compartidas con los procesos
// ---------------------------------------------------------------------------
// Solo existen páginas de los trozos que alguien mapeó. La página es la copia
// que ven los procesos; la bcache sigue siendo la verdad para read()/write().
// Coherencia: write() actualiza la página; read(), fsync, sync, umount, el
// cierre del último nodo y el hilo de volcado hacen "página -> bcache" cuando
// difieren (no hay forma barata de saber si un proceso escribió, así que se
// compara). Un mapeo no puede alargar el fichero (más allá del final = SIGBUS).
#define EXT2_PG 4096u

// Las bibliotecas (MAP_PRIVATE) comparten sus páginas entre procesos: un
// inodo puede tener decenas de miles; la búsqueda va por tabla hash.
#define EXT2_PG_HASH 1024u

static ext2_pg_t *ext2_pg_find(ext2_ino_t *ip, uint64_t pgoff) {
  if (!ip->pg_hash)
    return NULL;
  for (ext2_pg_t *p = ip->pg_hash[pgoff % EXT2_PG_HASH]; p; p = p->hnext)
    if (p->pgoff == pgoff)
      return p;
  return NULL;
}

// Copia a la bcache lo que los procesos hayan cambiado en la página.
static int ext2_pg_push(ext2_fs_t *fs, ext2_ino_t *ip, ext2_pg_t *pg) {
  uint8_t *mem = phys_to_virt(pg->phys);
  uint64_t base = pg->pgoff * EXT2_PG;
  if (base >= ip->size)
    return 0;
  int changed = 0, rc = 0, began = 0;
  for (uint32_t off = 0; off < EXT2_PG; off += fs->bs) {
    uint64_t pos = base + off;
    if (pos >= ip->size)
      break;
    uint32_t n = fs->bs;
    if (pos + n > ip->size)
      n = (uint32_t)(ip->size - pos);
    uint32_t pblk;
    int fresh;
    rc = ext2_imap(fs, ip, pos / fs->bs, &pblk);
    if (rc != 0)
      break;
    if (pblk == 0) { // hueco: solo si el proceso escribió algo distinto de ceros
      int zero = 1;
      for (uint32_t i = 0; i < n && zero; i++)
        if (mem[off + i])
          zero = 0;
      if (zero)
        continue;
      if (!began)
        rc = ext2_begin_write(fs);
      began = 1;
      if (rc == 0)
        rc = ext2_bmap_create(fs, ip, pos / fs->bs, EXT2_NEW_DATA, &pblk, &fresh);
      if (rc != 0) {
        LOG_WARN("[EXT2] %s: sin espacio para volcar una página mmap (ino %u)",
                 fs->bdev->name, ip->ino);
        break;
      }
      changed = 1;
    }
    bc_buf_t *b = bc_get(fs->bdev, pblk, fs->bs);
    if (!b) {
      rc = -EIO;
      break;
    }
    uint8_t *d = bc_data(b);
    if (memcmp(d, mem + off, n) != 0) {
      // Solo si hay algo que escribir, y una vez: puede cerrar la transaccion, y
      // un bloque recien asignado aun no consta en el inodo.
      if (!began)
        rc = ext2_begin_write(fs);
      began = 1;
      if (rc != 0) {
        bc_put(b);
        break;
      }
      memcpy(d, mem + off, n);
      bc_mark_dirty_data(b);
      changed = 1;
    }
    bc_put(b);
  }
  if (changed) {
    ip->di.i_mtime = ip->di.i_ctime = ext2_now();
    int frc = ext2_ip_flush(fs, ip);
    if (rc == 0)
      rc = frc;
  }
  return rc;
}

// Vuelca las páginas mapeadas de un inodo que alguien haya podido escribir (las
// que un fallo de escritura de un MAP_SHARED marcó: ext2_page_wnote) y que toquen
// [off, off+len). Con fs->lock tomado.
static int ext2_pg_sync_range(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t off, uint64_t len) {
  // Un fichero ya borrado pero abierto (mkstemp+unlink, memfd de Wine...)
  // conserva sus bloques hasta el último cierre: también se vuelca, o read()
  // no vería lo escrito por mmap.
  if (!ip->wpages || !fs->rw || !len)
    return 0;
  int rc = 0;
  uint64_t p0 = off / EXT2_PG, p1 = (off + len - 1) / EXT2_PG;
  if (p1 - p0 < 8) { // lectura corta: directo a sus paginas
    for (uint64_t i = p0; i <= p1; i++) {
      ext2_pg_t *p = ext2_pg_find(ip, i);
      if (p && p->wr)
        rc = ext2_pg_push(fs, ip, p) ?: rc;
    }
    return rc;
  }
  for (ext2_pg_t *p = ip->wpages; p; p = p->wnext) {
    if (p->pgoff < p0 || p->pgoff > p1)
      continue;
    int r = ext2_pg_push(fs, ip, p);
    if (r != 0)
      rc = r;
  }
  return rc;
}

static int ext2_pg_sync_ino(ext2_fs_t *fs, ext2_ino_t *ip) {
  return ext2_pg_sync_range(fs, ip, 0, 1ULL << 62);
}

static void ext2_pg_sync_all(ext2_fs_t *fs) {
  for (ext2_ino_t *ip = fs->icache; ip; ip = ip->next)
    if (ip->pages)
      ext2_pg_sync_ino(fs, ip);
}

// write()/truncate sobre un rango: las páginas mapeadas ven lo nuevo.
static void ext2_pg_pull(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t off,
                         uint64_t len) {
  if (!ip->pages || !len)
    return;
  uint64_t first = off / EXT2_PG;
  uint64_t last = (off + len - 1) / EXT2_PG;
  int by_hash = last - first < ip->npages; // rango corto: buscar página a página
  ext2_pg_t *p = by_hash ? NULL : ip->pages;
  for (uint64_t pi = first;; p = p ? p->next : NULL) {
    if (by_hash) {
      if (pi > last)
        break;
      p = ext2_pg_find(ip, pi++);
      if (!p)
        continue;
    } else if (!p) {
      break;
    }
    uint64_t base = p->pgoff * EXT2_PG;
    if (base >= off + len || base + EXT2_PG <= off)
      continue;
    uint64_t lo = off > base ? off : base;
    uint64_t hi = off + len < base + EXT2_PG ? off + len : base + EXT2_PG;
    uint8_t *dst = (uint8_t *)phys_to_virt(p->phys) + (lo - base);
    uint64_t valid = ip->size > lo ? (ip->size < hi ? ip->size : hi) - lo : 0;
    if (valid)
      ext2_read_data(fs, ip, ip->size, lo, (size_t)valid, dst);
    if (valid < hi - lo) // más allá del final: ceros
      memset(dst + valid, 0, (size_t)(hi - lo - valid));
  }
}

// Paginas de fichero mapeadas que retiene ext2 (para /proc/meminfo: Cached).
static uint64_t g_ext2_pg_count;
uint64_t ext2_cached_pages(void) { return __atomic_load_n(&g_ext2_pg_count, __ATOMIC_RELAXED); }

static void ext2_pg_free_all(ext2_ino_t *ip) {
  __atomic_fetch_sub(&g_ext2_pg_count, ip->npages, __ATOMIC_RELAXED);
  while (ip->pages) {
    ext2_pg_t *p = ip->pages;
    ip->pages = p->next;
    pmm_free_page(p->phys);
    kfree(p);
  }
  kfree(ip->pg_hash);
  ip->pg_hash = NULL;
  ip->npages = 0;
  ip->wpages = NULL;
}

static void ext2_iput(ext2_fs_t *fs, ext2_ino_t *ip) {
  if (!ip || --ip->refs > 0)
    return;
  ext2_rsv_drop(fs, ip); // cerrado: lo que no uso queda para otros
  if (ip->pages) { // último nodo: nadie mapea ya estas páginas
    if (ip->di.i_links_count) // borrado: sus bloques se liberan ahora
      ext2_pg_sync_ino(fs, ip);
    ext2_pg_free_all(ip);
  }
  if (ip->live && ip->di.i_links_count == 0 && ip->ino != EXT2_ROOT_INO &&
      fs->rw)
    ext2_evict(fs, ip);
  ext2_ino_unlink(&fs->icache, NULL, ip);
  if (ip->di.i_links_count == 0) {
    ext2_ino_free(fs, ip);
    return;
  }
  ext2_ino_link(&fs->idle, &fs->idle_tail, ip);
  fs->nidle++;
  ext2_idle_trim(fs, EXT2_IDLE_MAX);
}

// ---------------------------------------------------------------------------
// Directorios: insertar / quitar entradas
// ---------------------------------------------------------------------------
static inline uint32_t ext2_dirent_need(size_t nlen) {
  return (uint32_t)((8 + nlen + 3) & ~3u);
}

static void ext2_dirent_put(uint8_t *p, uint32_t ino, uint16_t rec_len,
                            const char *name, size_t nlen, uint8_t ft) {
  ext2_dirent_t d = {ino, rec_len, (uint8_t)nlen, ft};
  memcpy(p, &d, sizeof(d));
  if (nlen)
    memcpy(p + 8, name, nlen);
}

// metadata_csum: cada bloque de directorio termina en un "dirent" falso de 12 B
// (ino 0, tipo 0xDE) con el crc32c del bloque.
static int ext2_dir_has_tail(const ext2_fs_t *fs, const uint8_t *blk) {
  const uint8_t *t = blk + fs->bs - 12;
  uint32_t i0;
  uint16_t rl;
  memcpy(&i0, t, 4);
  memcpy(&rl, t + 4, 2);
  return i0 == 0 && rl == 12 && t[6] == 0 && t[7] == 0xDE;
}
static void ext2_dir_init_tail(const ext2_fs_t *fs, uint8_t *blk) {
  uint8_t *t = blk + fs->bs - 12;
  memset(t, 0, 12);
  uint16_t rl = 12;
  memcpy(t + 4, &rl, 2);
  t[7] = 0xDE;
}
static void ext2_dir_csum_set(const ext2_fs_t *fs, uint32_t ino, uint32_t gen,
                              uint8_t *blk) {
  if (!fs->csum || !ext2_dir_has_tail(fs, blk))
    return;
  uint32_t c = ext4_crc32c(fs->csum_seed, &ino, 4);
  c = ext4_crc32c(c, &gen, 4);
  c = ext4_crc32c(c, blk, fs->bs - 12);
  memcpy(blk + fs->bs - 4, &c, 4);
}

// Con checksums, un directorio htree se desindexa antes de tocarlo: los nodos
// del índice pasan a ser bloques vacíos con su cola y la raíz conserva solo
// "." y "..". Se hace una vez (se limpia EXT2_INDEX_FL).
static int ext2_dir_unindex(ext2_fs_t *fs, ext2_ino_t *dp) {
  if (!fs->csum || !(dp->di.i_flags & EXT2_INDEX_FL))
    return 0;
  uint64_t nblocks = (dp->size + fs->bs - 1) / fs->bs;
  for (uint64_t l = 0; l < nblocks; l++) {
    uint32_t pblk;
    int rc = ext2_imap(fs, dp, l, &pblk);
    if (rc != 0)
      return rc;
    if (pblk == 0)
      continue;
    bc_buf_t *b = bc_get(fs->bdev, pblk, fs->bs);
    if (!b)
      return -EIO;
    uint8_t *blk = bc_data(b);
    if (!ext2_dir_has_tail(fs, blk)) {
      uint32_t i0;
      uint16_t rl0, rl1;
      memcpy(&i0, blk, 4);
      memcpy(&rl0, blk + 4, 2);
      memcpy(&rl1, blk + 12 + 4, 2);
      if (l == 0 && rl0 == 12 && rl1 == fs->bs - 12) {
        uint16_t nrl = (uint16_t)(fs->bs - 24);
        memcpy(blk + 16, &nrl, 2);
        memset(blk + 24, 0, fs->bs - 24);
      } else if (l != 0 && i0 == 0 && rl0 == fs->bs) {
        memset(blk, 0, fs->bs);
        uint16_t nrl = (uint16_t)(fs->bs - 12);
        memcpy(blk + 4, &nrl, 2);
      } else {
        bc_put(b);
        return -EIO;
      }
      ext2_dir_init_tail(fs, blk);
      ext2_dir_csum_set(fs, dp->ino, dp->di.i_generation, blk);
      bc_mark_dirty(b);
    }
    bc_put(b);
  }
  dp->di.i_flags &= ~EXT2_INDEX_FL;
  return ext2_ip_flush(fs, dp);
}

static void ext2_dir_touch(ext2_fs_t *fs, ext2_ino_t *dp) {
  dp->di.i_mtime = dp->di.i_ctime = ext2_now();
  dp->di.i_flags &= ~EXT2_INDEX_FL; // escribimos lineal: sin árbol htree
  fs->gen++;
}

static int ext2_dir_add(ext2_fs_t *fs, ext2_ino_t *dp, const char *name,
                        size_t nlen, uint32_t ino, uint8_t ftype) {
  uint32_t need = ext2_dirent_need(nlen);
  uint64_t nblocks = (dp->size + fs->bs - 1) / fs->bs;
  uint8_t ft = fs->filetype ? ftype : 0;
  int urc = ext2_dir_unindex(fs, dp);
  if (urc != 0)
    return urc;
  // Se empieza donde cupo la ultima (ver dh_lblk).
  uint64_t l0 = need >= dp->dh_need && dp->dh_need ? dp->dh_lblk : 0;
  for (uint64_t l = l0; l < nblocks; l++) {
    uint32_t pblk;
    int rc = ext2_imap(fs, dp, l, &pblk);
    if (rc != 0)
      return rc;
    if (pblk == 0)
      continue;
    bc_buf_t *b = bc_get(fs->bdev, pblk, fs->bs);
    if (!b)
      return -EIO;
    uint8_t *blk = bc_data(b);
    uint32_t off = 0;
    uint32_t lim = (fs->csum && ext2_dir_has_tail(fs, blk)) ? fs->bs - 12 : fs->bs;
    for (int steps = 0; off < lim && steps < EXT2_MAX_DIR_ENTRIES_PER_BLOCK;
         steps++) {
      uint16_t rl;
      uint32_t eino;
      uint8_t nl;
      if (!ext2_dirent_ok(fs, blk, off, &rl, &eino, &nl)) {
        bc_put(b);
        return -EIO;
      }
      uint32_t used = eino ? ext2_dirent_need(nl) : 0;
      if (rl >= used + need) {
        if (eino) {
          uint16_t nrl = (uint16_t)used;
          memcpy(blk + off + 4, &nrl, 2);
          ext2_dirent_put(blk + off + used, ino, (uint16_t)(rl - used), name,
                          nlen, ft);
        } else {
          ext2_dirent_put(blk + off, ino, rl, name, nlen, ft);
        }
        ext2_dir_csum_set(fs, dp->ino, dp->di.i_generation, blk);
        bc_mark_dirty(b);
        bc_put(b);
        if (dp->dx)
          ext2_didx_add(fs, dp, name, nlen, l * fs->bs + off + used);
        dp->dh_lblk = (uint32_t)l;
        dp->dh_need = need;
        ext2_dir_touch(fs, dp);
        return ext2_ip_flush(fs, dp);
      }
      off += rl;
    }
    bc_put(b);
  }
  // Sin hueco: bloque nuevo al final.
  uint32_t pblk;
  int fresh;
  int rc = ext2_bmap_create(fs, dp, nblocks, EXT2_NEW_META, &pblk, &fresh);
  if (rc != 0) {
    ext2_ip_flush(fs, dp);
    return rc;
  }
  bc_buf_t *b = bc_get(fs->bdev, pblk, fs->bs);
  if (!b)
    return -EIO;
  ext2_dirent_put(bc_data(b), ino, (uint16_t)(fs->csum ? fs->bs - 12 : fs->bs), name, nlen, ft);
  if (fs->csum) {
    ext2_dir_init_tail(fs, bc_data(b));
    ext2_dir_csum_set(fs, dp->ino, dp->di.i_generation, bc_data(b));
  }
  bc_mark_dirty(b);
  bc_put(b);
  if (dp->dx)
    ext2_didx_add(fs, dp, name, nlen, nblocks * fs->bs);
  dp->dh_lblk = (uint32_t)nblocks;
  dp->dh_need = need;
  ext2_set_size(fs, dp, (nblocks + 1) * fs->bs);
  ext2_dir_touch(fs, dp);
  return ext2_ip_flush(fs, dp);
}

// Quita la entrada `name`. Devuelve su inodo en *ino_out.
static int ext2_dir_remove(ext2_fs_t *fs, ext2_ino_t *dp, const char *name,
                           size_t nlen, uint32_t *ino_out) {
  uint64_t nblocks = (dp->size + fs->bs - 1) / fs->bs;
  int urc = ext2_dir_unindex(fs, dp);
  if (urc != 0)
    return urc;
  uint64_t l = 0;
  if (dp->dx) { // directo a su bloque
    uint64_t at;
    int rc = ext2_didx_find(fs, dp, name, nlen, &at, ino_out);
    if (rc != 0)
      return rc;
    l = at / fs->bs;
    nblocks = l + 1;
  }
  for (; l < nblocks; l++) {
    uint32_t pblk;
    int rc = ext2_imap(fs, dp, l, &pblk);
    if (rc != 0)
      return rc;
    if (pblk == 0)
      continue;
    bc_buf_t *b = bc_get(fs->bdev, pblk, fs->bs);
    if (!b)
      return -EIO;
    uint8_t *blk = bc_data(b);
    uint32_t off = 0, prev = UINT32_MAX;
    for (int steps = 0; off < fs->bs && steps < EXT2_MAX_DIR_ENTRIES_PER_BLOCK;
         steps++) {
      uint16_t rl;
      uint32_t eino;
      uint8_t nl;
      if (!ext2_dirent_ok(fs, blk, off, &rl, &eino, &nl)) {
        bc_put(b);
        return -EIO;
      }
      if (eino && nl == nlen && memcmp(blk + off + 8, name, nlen) == 0) {
        if (prev != UINT32_MAX) {
          uint16_t prl;
          memcpy(&prl, blk + prev + 4, 2);
          prl = (uint16_t)(prl + rl);
          memcpy(blk + prev + 4, &prl, 2);
        } else {
          uint32_t z = 0;
          memcpy(blk + off, &z, 4);
        }
        ext2_dir_csum_set(fs, dp->ino, dp->di.i_generation, blk);
        bc_mark_dirty(b);
        bc_put(b);
        *ino_out = eino;
        ext2_didx_del(dp, name, nlen, l * fs->bs + off);
        if (l < dp->dh_lblk)
          dp->dh_lblk = (uint32_t)l;
        ext2_dir_touch(fs, dp);
        return ext2_ip_flush(fs, dp);
      }
      prev = off;
      off += rl;
    }
    bc_put(b);
  }
  return -ENOENT;
}

// 1 si el directorio solo contiene "." y "..".
static int ext2_dir_is_empty(ext2_fs_t *fs, ext2_ino_t *dp) {
  if (dp->dx && dp->dx_n > 2)
    return 0;
  uint64_t nblocks = (dp->size + fs->bs - 1) / fs->bs;
  for (uint64_t l = 0; l < nblocks; l++) {
    uint32_t pblk;
    if (ext2_imap(fs, dp, l, &pblk) != 0)
      return 0;
    if (pblk == 0)
      continue;
    bc_buf_t *b = bc_get(fs->bdev, pblk, fs->bs);
    if (!b)
      return 0;
    const uint8_t *blk = bc_data(b);
    uint32_t off = 0;
    for (int steps = 0; off < fs->bs && steps < EXT2_MAX_DIR_ENTRIES_PER_BLOCK;
         steps++) {
      uint16_t rl;
      uint32_t eino;
      uint8_t nl;
      if (!ext2_dirent_ok(fs, blk, off, &rl, &eino, &nl)) {
        bc_put(b);
        return 0;
      }
      if (eino) {
        const uint8_t *nm = blk + off + 8;
        int dot = nl == 1 && nm[0] == '.';
        int dotdot = nl == 2 && nm[0] == '.' && nm[1] == '.';
        if (!dot && !dotdot) {
          bc_put(b);
          return 0;
        }
      }
      off += rl;
    }
    bc_put(b);
  }
  return 1;
}

// ---------------------------------------------------------------------------
// Nodos VFS
// ---------------------------------------------------------------------------
static uint32_t ext2_decode_rdev(const ext2_inode_t *di) {
  uint32_t maj, min;
  if (di->i_block[0]) { // codificación antigua: 8+8 bits
    maj = (di->i_block[0] >> 8) & 0xFF;
    min = di->i_block[0] & 0xFF;
  } else { // nueva: i_block[1]
    uint32_t v = di->i_block[1];
    maj = (v & 0xFFF00) >> 8;
    min = (v & 0xFF) | ((v >> 12) & 0xFFF00);
  }
  return (maj << 8) | (min & 0xFF); // formato Aurora (major<<8|minor)
}

// Lee el destino de un symlink en buf (sin NUL). Longitud o -errno.
static int ext2_read_link(ext2_fs_t *fs, ext2_ino_t *ip, char *buf,
                          size_t bufsize) {
  const ext2_inode_t *di = &ip->di;
  uint64_t sz = ip->size;
  if (sz == 0 || sz > 4095)
    return -EIO;
  size_t n = sz < bufsize ? (size_t)sz : bufsize;
  int ea = di->i_file_acl ? (int)(fs->bs >> 9) : 0;
  if ((int)di->i_blocks - ea == 0) { // symlink rápido: vive en i_block[]
    if (sz >= sizeof(di->i_block))
      return -EIO;
    memcpy(buf, di->i_block, n);
    return (int)n;
  }
  int64_t rc = ext2_read_data(fs, ip, sz, 0, n, buf);
  return rc < 0 ? (int)rc : (int)rc;
}

static void ext2_refresh_vnode(vfs_node_t *n, const ext2_ino_t *ip) {
  const ext2_inode_t *di = &ip->di;
  n->size = (size_t)ip->size;
  n->mode = di->i_mode;
  n->uid = (uint32_t)di->i_uid | ((uint32_t)di->i_uid_high << 16);
  n->gid = (uint32_t)di->i_gid | ((uint32_t)di->i_gid_high << 16);
  n->mtime_sec = di->i_mtime;
  n->atime_sec = di->i_atime;
  n->ctime_sec = di->i_ctime;
  n->nlink = di->i_links_count ? di->i_links_count : VFS_NLINK_NONE;
  n->blocks = di->i_blocks ? di->i_blocks : VFS_BLOCKS_NONE;
}

// Suelta un inodo entre dos operaciones. Si mientras tanto lo borraron, soltarlo
// libera sus bloques: eso es una escritura.
static void ext2_iput_op(ext2_fs_t *fs, ext2_ino_t *ip) {
  if (ip && ip->refs == 1 && ip->di.i_links_count == 0 && fs->rw)
    ext2_begin_write(fs);
  ext2_iput(fs, ip);
}

// Inodo `name` del directorio `dp`, sin leer del disco con fs->lock. NULL y
// *err = 0 si existe pero no se pudo leer.
static ext2_ino_t *ext2_walk_step(ext2_fs_t *fs, ext2_ino_t *dp, const char *name,
                                  size_t nl, int *err) {
  for (int i = 0;; i++) {
    uint32_t ino = 0;
    EXT2_NOLOCK_IO(fs, *err = ext2_dir_lookup(fs, dp, name, nl, &ino));
    if (*err != 0)
      return NULL;
    uint32_t gen = fs->gen;
    ext2_ino_t *ip;
    if (i >= 8)
      return ext2_iget(fs, ino);
    EXT2_NOLOCK_IO(fs, ip = ext2_iget(fs, ino));
    // Al soltar el cerrojo pudieron borrar el nombre y reutilizar el inodo.
    if (fs->gen == gen)
      return ip;
    ext2_iput_op(fs, ip);
  }
}

// Trae el destino de un enlace simbolico lento sin fs->lock.
static void ext2_warm_link(ext2_fs_t *fs, ext2_ino_t *ip) {
  char c;
  if ((ip->di.i_mode & S_IFMT) == S_IFLNK)
    EXT2_NOLOCK_IO(fs, (void)ext2_read_link(fs, ip, &c, 1));
}

// Nodo VFS de `ip`; se queda con su referencia (la suelta si falla).
static vfs_node_t *ext2_make_node(ext2_fs_t *fs, ext2_ino_t *ip) {
  const ext2_inode_t *di = &ip->di;
  uint32_t type = di->i_mode & S_IFMT;
  ext2_node_t *en = NULL;
  vfs_node_t *n = NULL;
  if (di->i_links_count == 0 && ip->ino != EXT2_ROOT_INO)
    goto fail; // inodo borrado: no debería ser alcanzable
  en = kzalloc(sizeof(*en));
  n = vfs_node_new();
  if (!en || !n)
    goto fail;
  en->fs = fs;
  en->ino = ip->ino;
  en->ip = ip;
  if (type == S_IFLNK) {
    int len = ext2_read_link(fs, ip, n->link_target, VFS_PATH_MAX - 1);
    if (len <= 0) {
      LOG_WARN("[EXT2] %s: symlink ino %u ilegible o demasiado largo",
               fs->bdev->name, ip->ino);
      goto fail;
    }
    n->link_target[len] = '\0';
    n->is_symlink = 1;
  }
  n->flags = type == S_IFDIR ? VFS_DIRECTORY : VFS_FILE;
  n->inode = ip->ino;
  n->ops = &ext2_node_ops;
  n->fs = &ext2_fs_ops;
  n->priv = en;
  ext2_refresh_vnode(n, ip);
  if (type == S_IFCHR || type == S_IFBLK)
    n->rdev = ext2_decode_rdev(di);
  return n;
fail:
  ext2_iput(fs, ip);
  kfree(en);
  kfree(n);
  return NULL;
}

static vfs_node_t *ext2_lookup_ex(void *fs_priv, const char *path, char *link,
                                  size_t *pos) {
  ext2_fs_t *fs = fs_priv;
  *pos = 0;
  if (!fs || !path)
    return NULL;
  vfs_node_t *n = NULL;
  size_t end = 0; // fin del componente de `ip` en la ruta
  mutex_lock(&fs->lock);
  ext2_ino_t *ip;
  EXT2_NOLOCK_IO(fs, ip = ext2_iget(fs, EXT2_ROOT_INO));
  const char *p = path;
  while (ip) {
    while (*p == '/')
      p++;
    if (!*p) {
      ext2_warm_link(fs, ip);
      if (ip->refs == 1 && ip->di.i_links_count == 0 && ip->ino != EXT2_ROOT_INO) {
        ext2_iput_op(fs, ip); // borrado mientras se leia
        break;
      }
      n = ext2_make_node(fs, ip);
      break;
    }
    const char *seg = p;
    while (*p && *p != '/')
      p++;
    size_t nl = (size_t)(p - seg);
    uint32_t type = ip->di.i_mode & S_IFMT;
    if (type == S_IFLNK && link) { // sigue el VFS con su destino
      ext2_warm_link(fs, ip);
      int len = ext2_read_link(fs, ip, link, VFS_PATH_MAX - 1);
      if (len > 0) {
        link[len] = '\0';
        *pos = end;
      }
    }
    if (type != S_IFDIR && type != S_IFLNK)
      *pos = VFS_LK_ERR(ENOTDIR);
    else if (nl > EXT2_NAME_LEN && type == S_IFDIR)
      *pos = VFS_LK_ERR(ENAMETOOLONG);
    ext2_ino_t *nip = NULL;
    int err = -ENOENT;
    if (type == S_IFDIR && nl <= EXT2_NAME_LEN)
      nip = ext2_walk_step(fs, ip, seg, nl, &err);
    ext2_iput_op(fs, ip);
    ip = nip;
    if (err != 0)
      break;
    end = (size_t)(p - path);
  }
  mutex_unlock(&fs->lock);
  return n;
}

static vfs_node_t *ext2_lookup(void *fs_priv, const char *path) {
  size_t pos;
  return ext2_lookup_ex(fs_priv, path, NULL, &pos);
}

// Trae a la caché los bloques logicos [lb, lb+n) del fichero que falten, en
// peticiones de hasta 64 bloques fisicamente contiguos (los que ya estan se
// saltan). Para los fallos de pagina de mmap: en un pendrive cada peticion
// cuesta ~20 ms sea del tamano que sea, y el cargador de Wine/ld.so salta por
// todo el fichero (antes solo se leia hacia delante desde la pagina).
static int ext2_prefetch_collect(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lb,
                                 uint64_t n, struct ext2_run *out, int max,
                                 uint64_t *next);
static void ext2_prefetch(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lb, uint64_t n) {
  struct ext2_run r[8];
  uint64_t end = lb + n;
  int k;
  do {
    k = ext2_prefetch_collect(fs, ip, lb, end - lb, r, 8, &lb);
    for (int i = 0; i < k; i++)
      bc_readahead(fs->bdev, r[i].pblk, r[i].run, fs->bs);
  } while (k == 8 && lb < end);
}

// Como ext2_prefetch pero SIN lanzar la E/S: anota los tramos fisicos
// contiguos que faltan en la cache (hasta `max`). Con fs->lock tomado. La E/S
// la hace despues quien llama, ya sin el cerrojo.
static int ext2_prefetch_collect(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lb,
                                 uint64_t n, struct ext2_run *out, int max,
                                 uint64_t *next) {
  int cnt = 0;
  uint64_t flast = (ip->size + fs->bs - 1) / fs->bs;
  uint64_t end = lb < flast && n > flast - lb ? flast : lb + n;
  if (lb >= flast)
    end = lb;
  uint32_t have = 0, pblk = 0; // tramo de disco en curso
  while (lb < end && cnt < max) {
    if (!have) {
      if (ext2_map(fs, ip, lb, &pblk, &have) != 0)
        break;
      if (have > end - lb)
        have = (uint32_t)(end - lb);
      if (!pblk) {
        lb += have;
        have = 0;
        continue;
      }
    }
    uint32_t run = 0;
    while (run < 128 && run < have && !bc_present(fs->bdev, pblk + run))
      run++;
    if (run)
      out[cnt++] = (struct ext2_run){pblk, run};
    else
      run = 1;
    lb += run;
    pblk += run;
    have -= run;
  }
  if (next)
    *next = lb;
  return cnt;
}

// Igual, soltando fs->lock mientras se leen los bloques de indices que falten.
static int ext2_prefetch_collect_nl(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lb,
                                    uint64_t n, struct ext2_run *out, int max) {
  for (int i = 0; i < 6; i++) {
    uint32_t miss = 0;
    fs->map_miss = &miss;
    int nr = ext2_prefetch_collect(fs, ip, lb, n, out, max, NULL);
    fs->map_miss = NULL;
    if (nr || !miss)
      return nr;
    ext2_map_load(fs, miss);
  }
  return ext2_prefetch_collect(fs, ip, lb, n, out, max, NULL);
}

#define EXT2_FAULT_WIN (1024u * 1024u)     // ventana alrededor de un fallo
#define EXT2_FAULT_WHOLE (2u * 1024u * 1024u) // ficheros menores: enteros

// Falta en la cache el bloque logico `lb` de una lectura: trae de una vez lo que
// queda de ella (`rem` bloques) y algo mas. El disco se espera SIN fs->lock.
static void ext2_read_miss(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t lb,
                           uint64_t rem, uint64_t offset, size_t size, int seq) {
  struct ext2_run runs[16];
  mutex_lock(&fs->lock);
  uint64_t n = rem;
  if (seq) {
    n += offset >= 256 * 1024 || size == 4096 ? 127 : 31;
  } else if (size == 4096) {
    // Fallo de pagina de un mmap (lectura suelta de 4 KiB fuera de secuencia):
    // ventana de 1 MiB alineada alrededor, o el fichero entero si es pequeno. En
    // USB cada peticion cuesta lo mismo sea del tamano que sea.
    uint64_t w0 = 0, wl = ip->size;
    if (wl > EXT2_FAULT_WHOLE) {
      w0 = offset & ~(uint64_t)(EXT2_FAULT_WIN - 1);
      wl = EXT2_FAULT_WIN;
    }
    lb = w0 / fs->bs;
    n = (wl + fs->bs - 1) / fs->bs;
  }
  int nr = ext2_prefetch_collect_nl(fs, ip, lb, n, runs, 16);
  mutex_unlock(&fs->lock);
  for (int i = 0; i < nr; i++)
    bc_readahead(fs->bdev, runs[i].pblk, runs[i].run, fs->bs);
}

// Con fs->lock solo se traduce de bloques del fichero a bloques del disco; buscarlos
// en la cache, leerlos y copiarlos va sin el. Mientras rd_inflight != 0 no se da
// otro uso a ningun bloque liberado (ext2_reap_pend).
#define EXT2_RD_BATCH 64
static int64_t ext2_node_read(vfs_node_t *node, uint64_t offset, size_t size,
                              void *buf) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en || !buf)
    return -EINVAL;
  ext2_fs_t *fs = en->fs;
  ext2_ino_t *ip = en->ip;
  if ((ip->di.i_mode & S_IFMT) == S_IFDIR)
    return -EISDIR;
  uint8_t *dst = buf;
  size_t done = 0;
  int rc = 0;
  int tries = 0;
  int seq = offset == 0 || offset == ip->ra_next;
  uint32_t shift = fs->log_bs + 10, bs = fs->bs;
  while (done < size && rc == 0) {
    uint32_t pb[EXT2_RD_BATCH], nb = 0;
    uint64_t pos = offset + done, lb = pos >> shift;
    uint32_t boff = (uint32_t)pos & (bs - 1);
    bdev_idle_gate(fs->bdev); // ioprio "idle": solo con el disco libre
    mutex_lock(&fs->lock);
    if (!done && ip->wpages) // lo escrito por mmap debe verse en read()
      ext2_pg_sync_range(fs, ip, offset, size);
    if (pos >= ip->size) {
      mutex_unlock(&fs->lock);
      break;
    }
    size_t left = size - done;
    if (left > ip->size - pos)
      left = (size_t)(ip->size - pos);
    uint64_t rem = (boff + left + bs - 1) >> shift;
    uint32_t want = rem > EXT2_RD_BATCH ? EXT2_RD_BATCH : (uint32_t)rem;
    uint32_t miss = 0;
    if (tries < 6)
      fs->map_miss = &miss;
    while (nb < want) {
      uint32_t p, run;
      rc = ext2_map(fs, ip, lb + nb, &p, &run);
      if (rc != 0)
        break;
      for (; run && nb < want; run--)
        pb[nb++] = p ? p++ : 0;
    }
    fs->map_miss = NULL;
    if (rc != 0 && miss) { // faltan indices: lo que haya, o leerlos y repetir
      rc = 0;
      if (!nb) {
        tries++;
        ext2_map_load(fs, miss);
        mutex_unlock(&fs->lock);
        continue;
      }
    }
    tries = 0;
    __atomic_fetch_add(&fs->rd_inflight, 1, __ATOMIC_ACQUIRE);
    mutex_unlock(&fs->lock);
    for (uint32_t i = 0; i < nb; i++) {
      size_t n = bs - boff;
      if (n > left)
        n = left;
      if (!pb[i]) {
        memset(dst + done, 0, n);
      } else {
        bc_buf_t *b = bc_get_cached(fs->bdev, pb[i], bs);
        if (!b) {
          ext2_read_miss(fs, ip, lb + i, rem - i, offset, size, seq);
          b = bc_get(fs->bdev, pb[i], bs);
        }
        if (!b) {
          rc = -EIO;
          break;
        }
        memcpy(dst + done, (uint8_t *)bc_data(b) + boff, n);
        bc_put(b);
      }
      done += n;
      left -= n;
      boff = 0;
    }
    __atomic_fetch_sub(&fs->rd_inflight, 1, __ATOMIC_RELEASE);
  }
  if (done)
    ip->ra_next = offset + done;
  return done ? (int64_t)done : rc;
}

static int ext2_node_open(vfs_node_t *node, int flags) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en)
    return -EINVAL;
  if ((flags & (O_WRONLY | O_RDWR | 0x200 /*O_TRUNC*/)) && !en->fs->rw)
    return -EROFS;
  return 0;
}

static int ext2_node_close(vfs_node_t *node) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (en) {
    mutex_lock(&en->fs->lock);
    if (en->ip->refs == 1 && en->ip->di.i_links_count == 0 && en->fs->rw)
      ext2_begin_write(en->fs); // va a liberar el inodo: ext2_evict
    ext2_iput(en->fs, en->ip);
    mutex_unlock(&en->fs->lock);
    kfree(en);
    node->priv = NULL;
  }
  return 0;
}

static int ext2_node_readlink(vfs_node_t *node, char *buf, size_t bufsize) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en || (en->ip->di.i_mode & S_IFMT) != S_IFLNK || bufsize < 2)
    return -EINVAL;
  mutex_lock(&en->fs->lock);
  ext2_warm_link(en->fs, en->ip);
  int n = ext2_read_link(en->fs, en->ip, buf, bufsize - 1);
  mutex_unlock(&en->fs->lock);
  if (n < 0)
    return n;
  buf[n] = '\0';
  return n;
}

// Tipo de entrada para getdents a partir de file_type o de i_mode.
static uint32_t ext2_ft_to_vfs(uint8_t ft) {
  switch (ft) {
  case 2: return VFS_DIRECTORY;
  case 3: return VFS_CHARDEVICE;
  case 4: return VFS_BLK_ENT;
  case 5: return VFS_FIFO_ENT;
  case 6: return VFS_SOCK_ENT;
  case 7: return VFS_SYMLINK_ENT;
  default: return VFS_FILE;
  }
}
static uint32_t ext2_mode_to_vfs(uint16_t mode) {
  switch (mode & S_IFMT) {
  case S_IFDIR: return VFS_DIRECTORY;
  case S_IFCHR: return VFS_CHARDEVICE;
  case S_IFBLK: return VFS_BLK_ENT;
  case S_IFIFO: return VFS_FIFO_ENT;
  case S_IFSOCK: return VFS_SOCK_ENT;
  case S_IFLNK: return VFS_SYMLINK_ENT;
  default: return VFS_FILE;
  }
}

// readdir por índice con cursor cacheado en el nodo.
static int ext2_node_readdir(vfs_node_t *dir, uint64_t index,
                             vfs_dirent_t *out) {
  ext2_node_t *en = dir ? dir->priv : NULL;
  if (!en || !out)
    return -EINVAL;
  if ((en->ip->di.i_mode & S_IFMT) != S_IFDIR)
    return -ENOTDIR;
  ext2_fs_t *fs = en->fs;
  out->name[0] = '\0';
  out->type = 0;
  out->size = 0;

  mutex_lock(&fs->lock);
  uint64_t cur_idx = en->rd_index;
  uint32_t lblk = en->rd_lblk, off = en->rd_off;
  if (en->rd_gen != fs->gen) { // el directorio cambió: cursor inválido
    cur_idx = 0;
    lblk = 0;
    off = 0;
    en->rd_gen = fs->gen;
  }
  if (index < cur_idx) {
    cur_idx = 0;
    lblk = 0;
    off = 0;
  }
  uint64_t nblocks = (en->ip->size + fs->bs - 1) / fs->bs;
  int rc = 0;

  while (lblk < nblocks) {
    uint32_t pblk;
    rc = ext2_imap(fs, en->ip, lblk, &pblk);
    if (rc != 0)
      goto out;
    if (pblk == 0) {
      lblk++;
      off = 0;
      continue;
    }
    bc_buf_t *b = bc_get(fs->bdev, pblk, fs->bs);
    if (!b) {
      rc = -EIO;
      goto out;
    }
    const uint8_t *blk = bc_data(b);
    int steps = 0;
    while (off < fs->bs) {
      uint16_t rl;
      uint32_t ino;
      uint8_t nl;
      if (++steps > EXT2_MAX_DIR_ENTRIES_PER_BLOCK ||
          !ext2_dirent_ok(fs, blk, off, &rl, &ino, &nl)) {
        bc_put(b);
        rc = -EIO;
        goto out;
      }
      if (ino != 0 && ino <= fs->inodes_count) {
        if (cur_idx == index) {
          size_t n = nl < sizeof(out->name) - 1 ? nl : sizeof(out->name) - 1;
          memcpy(out->name, blk + off + 8, n);
          out->name[n] = '\0';
          uint8_t ft = fs->filetype ? ((const uint8_t *)blk)[off + 7] : 0;
          out->type = ext2_ft_to_vfs(ft);
          if (ft == 0) { // sin file_type: hay que mirar el inodo
            ext2_inode_t ci;
            if (ext2_read_inode(fs, ino, &ci) == 0) {
              out->type = ext2_mode_to_vfs(ci.i_mode);
              out->size = ci.i_size;
            }
          } else if (ft == 1) {
            ext2_inode_t ci;
            if (ext2_read_inode(fs, ino, &ci) == 0)
              out->size = ext2_file_size(fs, &ci);
          }
          // Siguiente posición para el siguiente índice.
          en->rd_index = index + 1;
          en->rd_lblk = lblk;
          en->rd_off = off + rl;
          bc_put(b);
          rc = 0;
          goto out;
        }
        cur_idx++;
      }
      off += rl;
    }
    bc_put(b);
    lblk++;
    off = 0;
  }
  // Fin del directorio: nombre vacío. Se deja el cursor al final.
  en->rd_index = cur_idx;
  en->rd_lblk = lblk;
  en->rd_off = 0;
out:
  mutex_unlock(&fs->lock);
  return rc;
}

// getdents: posicion = desplazamiento en el directorio. Borrar funde la entrada
// con la anterior y crear puede reutilizar ese hueco, asi que una posicion se
// ajusta recorriendo su bloque desde el principio.
static int ext2_iterate(vfs_node_t *dir, vfs_dirctx_t *c) {
  ext2_node_t *en = dir ? dir->priv : NULL;
  if (!en)
    return -EINVAL;
  ext2_ino_t *ip = en->ip;
  if ((ip->di.i_mode & S_IFMT) != S_IFDIR)
    return -ENOTDIR;
  ext2_fs_t *fs = en->fs;
  int rc = 0;
  mutex_lock(&fs->lock);
  for (uint64_t lb = 0; c->pos == 0 && ip->size > fs->bs && lb < ip->size / fs->bs;) {
    struct ext2_run r[8];
    uint64_t next = lb;
    int k = 0;
    EXT2_NOLOCK_IO(fs, k = ext2_prefetch_collect(fs, ip, lb, ip->size / fs->bs - lb,
                                                 r, 8, &next));
    if (k) {
      mutex_unlock(&fs->lock);
      for (int i = 0; i < k; i++)
        bc_readahead(fs->bdev, r[i].pblk, r[i].run, fs->bs);
      mutex_lock(&fs->lock);
    }
    if (k < 8 || next <= lb)
      break;
    lb = next;
  }
  while (rc == 0 && c->pos < ip->size) {
    uint64_t l = c->pos / fs->bs;
    uint32_t want = (uint32_t)(c->pos % fs->bs), pblk;
    bc_buf_t *b = NULL;
    EXT2_NOLOCK_IO(fs, {
      rc = ext2_imap(fs, ip, l, &pblk);
      if (rc == 0 && pblk && !(b = ext2_map_get(fs, pblk)))
        rc = -EIO;
    });
    if (rc != 0)
      break;
    if (b) {
      const uint8_t *blk = bc_data(b);
      for (uint32_t off = 0; off < fs->bs;) {
        uint16_t rl;
        uint32_t ino;
        uint8_t nl;
        if (!ext2_dirent_ok(fs, blk, off, &rl, &ino, &nl)) {
          rc = -EIO;
          break;
        }
        if (off >= want && ino && ino <= fs->inodes_count) {
          uint8_t ft = fs->filetype ? blk[off + 7] : 0;
          uint32_t t = ext2_ft_to_vfs(ft);
          ext2_inode_t ci;
          if (!ft && ext2_read_inode(fs, ino, &ci) == 0)
            t = ext2_mode_to_vfs(ci.i_mode);
          if (c->emit(c, (const char *)blk + off + 8, nl, ino, t,
                      l * fs->bs + off + rl)) {
            c->pos = l * fs->bs + off;
            bc_put(b);
            goto out;
          }
        }
        off += rl;
      }
      bc_put(b);
      if (rc != 0)
        break;
    }
    c->pos = (l + 1) * fs->bs;
  }
out:
  mutex_unlock(&fs->lock);
  return rc;
}

static int ext2_statfs(void *fs_priv, struct vfs_statfs *out) {
  ext2_fs_t *fs = fs_priv;
  if (!fs || !out)
    return -EINVAL;
  memset(out, 0, sizeof(*out));
  out->f_type = EXT2_MAGIC;
  out->f_bsize = fs->bs;
  out->f_frsize = fs->bs;
  out->f_blocks = fs->blocks_count;
  out->f_bfree = fs->free_blocks;
  out->f_bavail = fs->free_blocks > fs->r_blocks_count
                      ? fs->free_blocks - fs->r_blocks_count
                      : 0;
  out->f_files = fs->inodes_count;
  out->f_ffree = fs->free_inodes;
  out->f_namelen = EXT2_NAME_LEN;
  return 0;
}

// ---------------------------------------------------------------------------
// E2: operaciones de escritura sobre nodos VFS
// ---------------------------------------------------------------------------
static int ext2_enable_large_file(ext2_fs_t *fs) {
  if (fs->ro_compat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE)
    return 0;
  fs->ro_compat |= EXT2_FEATURE_RO_COMPAT_LARGE_FILE;
  return ext2_sb_commit(fs, 0); // a disco ya: el FS tiene ficheros >2 GiB
}

static int64_t ext2_node_write(vfs_node_t *node, uint64_t offset, size_t size,
                               const void *buf) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en || (!buf && size))
    return -EINVAL;
  ext2_fs_t *fs = en->fs;
  ext2_ino_t *ip = en->ip;
  if (size == 0)
    return 0;

  mutex_lock(&fs->lock);
  int was_append = offset == (uint64_t)-1;
  if (was_append) // O_APPEND: al final real del inodo compartido
    offset = ip->size;
  int64_t done = 0;
  if (offset + size < offset) {
    mutex_unlock(&fs->lock);
    return -EFBIG;
  }
  // Los bloques de los extremos se cambian a medias: hay que leerlos antes, y eso
  // sin el cerrojo.
  for (int k = 0; k < 2 && (ip->di.i_mode & S_IFMT) == S_IFREG; k++) {
    uint64_t at = k ? offset + size : offset;
    if (at % fs->bs && at / fs->bs * fs->bs < ip->size)
      EXT2_NOLOCK_IO(fs, {
        uint32_t p;
        if (ext2_imap(fs, ip, at / fs->bs, &p) == 0 && p)
          bc_put(ext2_map_get(fs, p));
      });
  }
  if (was_append) // otro pudo alargarlo mientras tanto
    offset = ip->size;
  int rc = ext2_begin_write_n(fs, 64 + size / fs->bs + size / fs->bs / 64);
  if (rc != 0)
    goto out;
  if ((ip->di.i_mode & S_IFMT) != S_IFREG) {
    rc = ((ip->di.i_mode & S_IFMT) == S_IFDIR) ? -EISDIR : -EINVAL;
    goto out;
  }
  if ((ip->di.i_flags & EXT2_IMMUTABLE_FL) ||
      ((ip->di.i_flags & EXT2_APPEND_FL) && offset != ip->size)) {
    rc = -EPERM;
    goto out;
  }
  uint64_t end = offset + size;
  if (end > 0x7fffffffULL && !fs->rev1) {
    rc = -EFBIG;
    goto out;
  }
  if (end > 0x7fffffffULL && (rc = ext2_enable_large_file(fs)) != 0)
    goto out;

  const uint8_t *src = buf;
  int touched = 0; // cambio algo del inodo
  while ((size_t)done < size) {
    uint64_t pos = offset + (uint64_t)done;
    uint64_t lblk = pos / fs->bs;
    uint32_t boff = (uint32_t)(pos % fs->bs);
    size_t n = fs->bs - boff;
    if (n > size - (size_t)done)
      n = size - (size_t)done;
    uint32_t pblk;
    int fresh;
    // Una escritura enorme puede no caber en una transaccion: se cierra aqui, con el
    // inodo contando lo escrito hasta ahora.
    if (fs->jn && done && bc_dirty_meta(fs->bdev) > ext2_jnl_high(fs)) {
      if (pos > ip->size)
        ext2_set_size(fs, ip, pos);
      touched = 1;
      rc = ext2_ip_flush(fs, ip);
      if (rc == 0)
        rc = ext2_begin_write_n(fs, 64 + (size - (size_t)done) / fs->bs);
      if (rc != 0)
        break;
    }
    rc = ext2_bmap_create(fs, ip, lblk, EXT2_NEW_RAW, &pblk, &fresh);
    if (rc != 0) {
      touched = 1; // puede haber cambiado el arbol antes de fallar
      break;
    }
    touched |= fresh;
    bc_buf_t *b = (n == fs->bs || fresh) ? bc_get_over(fs->bdev, pblk, fs->bs)
                                         : bc_get(fs->bdev, pblk, fs->bs);
    if (!b) {
      rc = -EIO;
      break;
    }
    uint8_t *d = bc_data(b);
    if (fresh && n != fs->bs) { // el resto del bloque nuevo, a ceros
      memset(d, 0, boff);
      memset(d + boff + n, 0, fs->bs - boff - n);
    }
    memcpy(d + boff, src + done, n);
    if (fresh || pos + n > ip->size)
      bc_mark_dirty_data(b);
    else
      bc_mark_dirty_over(b, ip->ino);
    bc_put(b);
    done += (int64_t)n;
  }
  if (done > 0) {
    uint32_t now = ext2_now();
    if (offset + (uint64_t)done > ip->size) {
      ext2_set_size(fs, ip, offset + (uint64_t)done);
      touched = 1;
    }
    if (ip->di.i_mtime != now || ip->di.i_ctime != now) {
      ip->di.i_mtime = ip->di.i_ctime = now;
      touched = 1;
    }
    int frc = touched ? ext2_ip_flush(fs, ip) : 0;
    if (frc != 0 && rc == 0)
      rc = frc;
    if (ip->pages)
      ext2_pg_pull(fs, ip, offset, (uint64_t)done);
    ext2_refresh_vnode(node, ip);
  }
  // Si los bloques cambiaron pero no se escribió nada (ENOSPC a medias):
  if (done == 0 && rc != 0)
    ext2_ip_flush(fs, ip);
out:
  mutex_unlock(&fs->lock);
  if (done > 0) {
    bc_balance(fs->bdev, fs->bs);
    if (bc_dirty_ordered(fs->bdev) > EXT2_ORD_KICK)
      ext2_kick_flushd_for(KICK_DATA);
  }
  return done > 0 ? done : rc;
}

static int ext2_node_truncate(vfs_node_t *node, uint64_t new_size) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en)
    return -EINVAL;
  ext2_fs_t *fs = en->fs;
  ext2_ino_t *ip = en->ip;
  mutex_lock(&fs->lock);
  int rc = ext2_begin_write(fs);
  if (rc != 0)
    goto out;
  if ((ip->di.i_mode & S_IFMT) != S_IFREG) {
    rc = ((ip->di.i_mode & S_IFMT) == S_IFDIR) ? -EISDIR : -EINVAL;
    goto out;
  }
  if (ip->di.i_flags & EXT2_PROTECT_FL) {
    rc = -EPERM;
    goto out;
  }
  if (new_size == ip->size)
    goto out;
  if (new_size > 0x7fffffffULL && (rc = ext2_enable_large_file(fs)) != 0)
    goto out;
  uint32_t idx[4];
  if (!(ip->di.i_flags & EXT4_EXTENTS_FL) &&
      ext2_path(fs, (new_size + fs->bs - 1) / fs->bs, idx) < 0 &&
      new_size > ip->size) {
    rc = -EFBIG;
    goto out;
  }
  if (ip->pages)
    ext2_pg_sync_ino(fs, ip); // antes de cambiar el tamaño
  if (new_size < ip->size) {
    if ((rc = ext2_trunc_steps(fs, ip, (new_size + fs->bs - 1) / fs->bs, 0)) != 0)
      goto out;
    ext2_trunc_blocks(fs, ip, (new_size + fs->bs - 1) / fs->bs);
    uint32_t tail = (uint32_t)(new_size % fs->bs);
    if (tail) { // el resto del último bloque debe quedar a ceros
      uint32_t pblk;
      if (ext2_imap(fs, ip, new_size / fs->bs, &pblk) == 0 && pblk) {
        bc_buf_t *b = bc_get(fs->bdev, pblk, fs->bs);
        if (b) {
          memset((uint8_t *)bc_data(b) + tail, 0, fs->bs - tail);
          bc_mark_dirty_data(b); // es dato: nunca por el journal
          bc_put(b);
        }
      }
    }
  }
  ext2_set_size(fs, ip, new_size);
  ip->di.i_mtime = ip->di.i_ctime = ext2_now();
  rc = ext2_ip_flush(fs, ip);
  if (ip->pages)
    ext2_pg_pull(fs, ip, new_size, 1ULL << 40); // todo lo que queda más allá: ceros
  ext2_refresh_vnode(node, ip);
out:
  mutex_unlock(&fs->lock);
  return rc;
}

static int ext2_name_check(const char *name, size_t nl) {
  if (nl == 0)
    return -EINVAL;
  if (nl > EXT2_NAME_LEN)
    return -ENAMETOOLONG;
  for (size_t i = 0; i < nl; i++)
    if (name[i] == '/')
      return -EINVAL;
  return 0;
}

static uint8_t ext2_type_to_ft(uint16_t type) {
  switch (type) {
  case S_IFREG: return 1;
  case S_IFDIR: return 2;
  case S_IFCHR: return 3;
  case S_IFBLK: return 4;
  case S_IFIFO: return 5;
  case S_IFSOCK: return 6;
  case S_IFLNK: return 7;
  default: return 0;
  }
}

static void ext2_encode_rdev(ext2_inode_t *di, uint32_t rdev) {
  uint32_t maj = (rdev >> 8) & 0xFFF, min = rdev & 0xFF;
  memset(di->i_block, 0, sizeof(di->i_block));
  if (maj < 256 && min < 256)
    di->i_block[0] = (maj << 8) | min;
  else
    di->i_block[1] = (min & 0xFF) | (maj << 8) | ((min & ~0xFFu) << 12);
}

// Crea un inodo (fichero, directorio, symlink, dispositivo, FIFO, socket) con
// nombre `name` en `dvn`.
static int ext2_new_inode_op(vfs_node_t *dvn, const char *name, uint32_t mode,
                             uint32_t rdev, const char *target) {
  ext2_node_t *den = dvn ? dvn->priv : NULL;
  if (!den || !name)
    return -EINVAL;
  ext2_fs_t *fs = den->fs;
  ext2_ino_t *dp = den->ip;
  size_t nl = strlen(name);
  int rc = ext2_name_check(name, nl);
  if (rc != 0)
    return rc;
  uint16_t type = (uint16_t)(mode & S_IFMT);
  if (type == 0)
    type = S_IFREG;
  size_t tlen = target ? strlen(target) : 0;
  if (type == S_IFLNK && (tlen == 0 || tlen >= VFS_PATH_MAX))
    return tlen ? -ENAMETOOLONG : -EINVAL;

  mutex_lock(&fs->lock);
  rc = ext2_begin_write(fs);
  if (rc != 0)
    goto out;
  if ((dp->di.i_mode & S_IFMT) != S_IFDIR) {
    rc = -ENOTDIR;
    goto out;
  }
  if (dp->di.i_links_count == 0) {
    rc = -ENOENT;
    goto out;
  }
  if ((nl == 1 && name[0] == '.') || (nl == 2 && name[0] == '.' && name[1] == '.')) {
    rc = -EEXIST;
    goto out;
  }
  uint32_t tmp;
  rc = ext2_dir_lookup(fs, dp, name, nl, &tmp);
  if (rc == 0) {
    rc = -EEXIST;
    goto out;
  }
  if (rc != -ENOENT)
    goto out;
  if (type == S_IFDIR && dp->di.i_links_count >= EXT2_LINK_MAX) {
    rc = -EMLINK;
    goto out;
  }
  if (type != S_IFREG && type != S_IFDIR && type != S_IFLNK &&
      type != S_IFCHR && type != S_IFBLK && type != S_IFIFO &&
      type != S_IFSOCK) {
    rc = -EINVAL;
    goto out;
  }

  uint32_t ino;
  rc = ext2_alloc_inode(fs, dp->ino, type == S_IFDIR, &ino);
  if (rc != 0)
    goto out;

  ext2_ino_t nip;
  memset(&nip, 0, sizeof(nip));
  nip.ino = ino;
  ext2_inode_t *di = &nip.di;
  process_t *pr = process_current();
  uint32_t uid = pr ? pr->euid : 0, gid = pr ? pr->egid : 0;
  if (dp->di.i_mode & S_ISGID) { // directorio setgid: hereda el grupo
    gid = (uint32_t)dp->di.i_gid | ((uint32_t)dp->di.i_gid_high << 16);
    if (type == S_IFDIR)
      mode |= S_ISGID;
  }
  di->i_mode = (uint16_t)(type | (mode & 07777));
  di->i_uid = (uint16_t)uid;
  di->i_uid_high = (uint16_t)(uid >> 16);
  di->i_gid = (uint16_t)gid;
  di->i_gid_high = (uint16_t)(gid >> 16);
  di->i_atime = di->i_ctime = di->i_mtime = ext2_now();
  di->i_links_count = (type == S_IFDIR) ? 2 : 1;
  di->i_generation = ext2_now() ^ (ino * 2654435761u);

  uint32_t data_blk = 0;
  // En un FS con extents los ficheros, directorios y symlinks lentos nacen con
  // árbol de extents (raíz vacía en i_block).
  int use_ext = (fs->incompat & EXT4_FEATURE_INCOMPAT_EXTENTS) &&
                (type == S_IFREG || type == S_IFDIR ||
                 (type == S_IFLNK && tlen >= sizeof(di->i_block)));
  if (use_ext) {
    di->i_flags |= EXT4_EXTENTS_FL;
    memset(di->i_block, 0, sizeof(di->i_block));
    e4_write_hdr((uint8_t *)di->i_block, 0, 4, 0);
  }
  if (type == S_IFDIR) {
    rc = ext2_new_zero_block(fs, ext2_group_first(fs, (ino - 1) / fs->inodes_per_group),
                             &data_blk);
    if (rc != 0)
      goto undo_inode;
    bc_buf_t *b = bc_get(fs->bdev, data_blk, fs->bs);
    if (!b) {
      rc = -EIO;
      goto undo_block;
    }
    uint8_t *d = bc_data(b);
    uint8_t ft = fs->filetype ? 2 : 0;
    ext2_dirent_put(d, ino, 12, ".", 1, ft);
    ext2_dirent_put(d + 12, dp->ino, (uint16_t)(fs->csum ? fs->bs - 24 : fs->bs - 12), "..", 2, ft);
    if (fs->csum) {
      ext2_dir_init_tail(fs, d);
      ext2_dir_csum_set(fs, ino, di->i_generation, d);
    }
    bc_mark_dirty(b);
    bc_put(b);
    if (use_ext)
      e4_first_extent(di, data_blk);
    else
      di->i_block[0] = data_blk;
    di->i_blocks = fs->bs >> 9;
    ext2_set_size(fs, &nip, fs->bs);
  } else if (type == S_IFLNK) {
    if (tlen < sizeof(di->i_block)) { // symlink rápido
      memcpy(di->i_block, target, tlen);
    } else {
      rc = ext2_new_zero_block(fs, ext2_group_first(fs, (ino - 1) / fs->inodes_per_group),
                               &data_blk);
      if (rc != 0)
        goto undo_inode;
      bc_buf_t *b = bc_get(fs->bdev, data_blk, fs->bs);
      if (!b) {
        rc = -EIO;
        goto undo_block;
      }
      memcpy(bc_data(b), target, tlen);
      bc_mark_dirty(b);
      bc_put(b);
      if (use_ext)
        e4_first_extent(di, data_blk);
      else
        di->i_block[0] = data_blk;
      di->i_blocks = fs->bs >> 9;
    }
    ext2_set_size(fs, &nip, tlen);
  } else if (type == S_IFCHR || type == S_IFBLK) {
    ext2_encode_rdev(di, rdev);
  }

  rc = ext2_write_inode(fs, ino, di, 1);
  if (rc != 0)
    goto undo_block;
  rc = ext2_dir_add(fs, dp, name, nl, ino, ext2_type_to_ft(type));
  if (rc != 0) {
    di->i_links_count = 0;
    di->i_dtime = ext2_now();
    ext2_write_inode(fs, ino, di, 0);
    goto undo_block;
  }
  if (type == S_IFDIR) { // ".." del hijo apunta al padre
    dp->di.i_links_count++;
    ext2_ip_flush(fs, dp);
  }
  goto out;

undo_block:
  if (data_blk)
    ext2_free_block_now(fs, data_blk, 1);
undo_inode:
  ext2_free_inode_now(fs, ino, type == S_IFDIR);
out:
  mutex_unlock(&fs->lock);
  return rc;
}

static int ext2_create_op(vfs_node_t *dir, const char *name, uint32_t mode) {
  return ext2_new_inode_op(dir, name, S_IFREG | (mode & 07777), 0, NULL);
}
static int ext2_mkdir_op(vfs_node_t *dir, const char *name, uint32_t mode) {
  return ext2_new_inode_op(dir, name, S_IFDIR | (mode & 07777), 0, NULL);
}
static int ext2_mknod_op(vfs_node_t *dir, const char *name, uint32_t mode,
                         uint32_t rdev) {
  uint32_t t = mode & S_IFMT;
  if (t == 0) { // vfs_mknod() quita el tipo: con rdev es un char device
    t = rdev ? S_IFCHR : S_IFREG;
    mode |= t;
  }
  if (t != S_IFCHR && t != S_IFBLK && t != S_IFIFO && t != S_IFSOCK && t != S_IFREG)
    return -EPERM;
  return ext2_new_inode_op(dir, name, mode, rdev, NULL);
}
static int ext2_symlink_op(vfs_node_t *dir, const char *name,
                           const char *target) {
  if (!target)
    return -EINVAL;
  return ext2_new_inode_op(dir, name, S_IFLNK | 0777, 0, target);
}

// unlink(2) y rmdir(2): borra la entrada; el inodo se libera al cerrarse el
// último nodo abierto sobre él.
static int ext2_unlink_op(vfs_node_t *dvn, const char *name) {
  ext2_node_t *den = dvn ? dvn->priv : NULL;
  if (!den || !name)
    return -EINVAL;
  ext2_fs_t *fs = den->fs;
  ext2_ino_t *dp = den->ip;
  size_t nl = strlen(name);
  int rc = ext2_name_check(name, nl);
  if (rc != 0)
    return rc;
  if ((nl == 1 && name[0] == '.') || (nl == 2 && name[0] == '.' && name[1] == '.'))
    return -EINVAL;

  mutex_lock(&fs->lock);
  rc = ext2_begin_write(fs);
  if (rc != 0)
    goto out;
  if ((dp->di.i_mode & S_IFMT) != S_IFDIR) {
    rc = -ENOTDIR;
    goto out;
  }
  uint32_t ino;
  rc = ext2_dir_lookup(fs, dp, name, nl, &ino);
  if (rc != 0)
    goto out;
  ext2_ino_t *cip = ext2_iget(fs, ino);
  if (!cip) {
    rc = -EIO;
    goto out;
  }
  int isdir = (cip->di.i_mode & S_IFMT) == S_IFDIR;
  if (cip->di.i_flags & EXT2_PROTECT_FL) {
    rc = -EPERM;
    ext2_iput(fs, cip);
    goto out;
  }
  if (isdir && !ext2_dir_is_empty(fs, cip)) {
    rc = -ENOTEMPTY;
    ext2_iput(fs, cip);
    goto out;
  }
  uint32_t rino;
  rc = ext2_dir_remove(fs, dp, name, nl, &rino);
  if (rc != 0) {
    ext2_iput(fs, cip);
    goto out;
  }
  if (isdir) {
    cip->di.i_links_count = 0;
    if (dp->di.i_links_count > 2)
      dp->di.i_links_count--;
    ext2_ip_flush(fs, dp);
  } else if (cip->di.i_links_count > 0) {
    cip->di.i_links_count--;
  }
  cip->di.i_ctime = ext2_now();
  if (cip->di.i_links_count == 0)
    cip->di.i_dtime = ext2_now();
  ext2_ip_flush(fs, cip);
  if (cip->di.i_links_count == 0 && cip->refs > 1)
    ext2_orphan_add(fs, cip); // sigue abierto: a la lista de huérfanos
  ext2_iput(fs, cip); // si era el último, se libera aquí
out:
  mutex_unlock(&fs->lock);
  return rc;
}

static int ext2_chmod_op(vfs_node_t *node, uint32_t mode) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en)
    return -EINVAL;
  ext2_fs_t *fs = en->fs;
  mutex_lock(&fs->lock);
  int rc = ext2_begin_write(fs);
  if (rc == 0 && (en->ip->di.i_flags & EXT2_IMMUTABLE_FL))
    rc = -EPERM;
  if (rc == 0) {
    en->ip->di.i_mode =
        (uint16_t)((en->ip->di.i_mode & S_IFMT) | (mode & 07777));
    en->ip->di.i_ctime = ext2_now();
    rc = ext2_ip_flush(fs, en->ip);
    ext2_refresh_vnode(node, en->ip);
  }
  mutex_unlock(&fs->lock);
  return rc;
}

static int ext2_chown_op(vfs_node_t *node, uint32_t uid, uint32_t gid) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en)
    return -EINVAL;
  ext2_fs_t *fs = en->fs;
  mutex_lock(&fs->lock);
  int rc = ext2_begin_write(fs);
  if (rc == 0 && (en->ip->di.i_flags & EXT2_IMMUTABLE_FL))
    rc = -EPERM;
  if (rc == 0) {
    ext2_inode_t *di = &en->ip->di;
    if (uid != (uint32_t)-1) {
      di->i_uid = (uint16_t)uid;
      di->i_uid_high = (uint16_t)(uid >> 16);
    }
    if (gid != (uint32_t)-1) {
      di->i_gid = (uint16_t)gid;
      di->i_gid_high = (uint16_t)(gid >> 16);
    }
    di->i_ctime = ext2_now();
    rc = ext2_ip_flush(fs, en->ip);
    ext2_refresh_vnode(node, en->ip);
  }
  mutex_unlock(&fs->lock);
  return rc;
}

static int ext2_utimes_op(vfs_node_t *node, int64_t mtime_sec) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en)
    return -EINVAL;
  ext2_fs_t *fs = en->fs;
  mutex_lock(&fs->lock);
  int rc = ext2_begin_write(fs);
  if (rc == 0 && (en->ip->di.i_flags & EXT2_IMMUTABLE_FL))
    rc = -EPERM;
  if (rc == 0) {
    en->ip->di.i_mtime = (uint32_t)mtime_sec;
    en->ip->di.i_ctime = ext2_now();
    rc = ext2_ip_flush(fs, en->ip);
    ext2_refresh_vnode(node, en->ip);
  }
  mutex_unlock(&fs->lock);
  return rc;
}

// FS_IOC_GETFLAGS / SETFLAGS / GETVERSION (lsattr, chattr).
static int64_t ext2_node_ioctl(vfs_node_t *node, unsigned long req,
                               uint64_t arg) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en)
    return -ENOTTY;
  ext2_fs_t *fs = en->fs;
  ext2_ino_t *ip = en->ip;
  process_t *p = process_current();
  if (req == FS_IOC_GETFLAGS_ || req == FS_IOC_GETVERSION_) {
    mutex_lock(&fs->lock);
    long v = (req == FS_IOC_GETFLAGS_) ? (long)ip->di.i_flags : (long)ip->di.i_generation;
    mutex_unlock(&fs->lock);
    return copy_to_user((void *)arg, &v, sizeof(v)) < 0 ? -EFAULT : 0;
  }
  if (req != FS_IOC_SETFLAGS_)
    return -ENOTTY;
  long v = 0;
  if (copy_from_user(&v, (void *)arg, sizeof(v)) < 0)
    return -EFAULT;
  uint32_t want = (uint32_t)v & EXT2_USER_FLAGS;
  mutex_lock(&fs->lock);
  int rc = ext2_begin_write(fs);
  if (rc == 0) {
    uint32_t old = ip->di.i_flags;
    uint32_t uid = ip->di.i_uid | ((uint32_t)ip->di.i_uid_high << 16);
    if (!p || (p->euid != 0 && p->euid != uid))
      rc = -EPERM;
    else if (((old ^ want) & EXT2_PROTECT_FL) && p->euid != 0)
      rc = -EPERM; // immutable/append-only: solo root (CAP_LINUX_IMMUTABLE)
    else {
      ip->di.i_flags = (old & ~EXT2_USER_FLAGS) | want;
      ip->di.i_ctime = ext2_now();
      rc = ext2_ip_flush(fs, ip);
    }
  }
  mutex_unlock(&fs->lock);
  return rc;
}

static int ext2_fsync_op(vfs_node_t *node) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en)
    return -EINVAL;
  mutex_lock(&en->fs->lock);
  ext2_pg_sync_ino(en->fs, en->ip); // cambios hechos a través de mmap
  mutex_unlock(&en->fs->lock);
  return bc_sync_ino(en->fs->bdev, en->ip->ino) == 0 ? 0 : -EIO;
}

// Todo lo de la pagina `po` esta en el bcache (o es hueco): copiarla no lee del disco.
// Si no, *need = bloque del disco que falta (0 = error).
static int ext2_pg_ready(ext2_fs_t *fs, ext2_ino_t *ip, uint64_t po, uint32_t *need) {
  uint32_t miss = 0;
  int ok = 1;
  uint64_t lb = po * EXT2_PG / fs->bs, end = lb + EXT2_PG / fs->bs;
  uint64_t last = (ip->size + fs->bs - 1) / fs->bs;
  if (end > last)
    end = last;
  fs->map_miss = &miss;
  for (; ok && lb < end; lb++) {
    uint32_t p;
    if (ext2_imap(fs, ip, lb, &p) != 0) {
      ok = 0;
    } else if (p && !bc_present(fs->bdev, p)) {
      ok = 0;
      miss = p;
      fs->miss_run = 1;
    }
  }
  fs->map_miss = NULL;
  *need = miss;
  return ok;
}

// mmap(MAP_SHARED): página `pgoff` (4 KiB) del fichero. Más allá del final
// -> -EFAULT (el proceso recibe SIGBUS). La página vive mientras el inodo.
static int ext2_get_page_op(vfs_node_t *node, uint64_t pgoff, uint64_t *phys_out) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en || !phys_out)
    return -EINVAL;
  ext2_fs_t *fs = en->fs;
  ext2_ino_t *ip = en->ip;
  if (EXT2_PG % fs->bs)
    return -ENODEV;
  // Pagina aun no cacheada: traer su ventana (256 KiB, desde el grupo de 32
  // paginas que mapeara fault_shared) al bcache SIN el cerrojo
  // del sistema de ficheros, para que otros procesos no esperen al disco.
  {
    struct ext2_run runs[8];
    int nr = 0;
    mutex_lock(&fs->lock);
    if ((ip->di.i_mode & S_IFMT) == S_IFREG && pgoff * EXT2_PG < ip->size &&
        !ext2_pg_find(ip, pgoff))
      nr = ext2_prefetch_collect_nl(fs, ip, (pgoff & ~31ull) * EXT2_PG / fs->bs,
                                    64 * 1024 / fs->bs * 4, runs, 8);
    mutex_unlock(&fs->lock);
    for (int i = 0; i < nr; i++)
      bc_readahead(fs->bdev, runs[i].pblk, runs[i].run, fs->bs);
  }
  mutex_lock(&fs->lock);
  // Lo que siga faltando (la cache lo ha echado, o la lectura fallo), sin el cerrojo.
  for (int i = 0; i < 16; i++) {
    uint32_t need;
    if ((ip->di.i_mode & S_IFMT) != S_IFREG || pgoff * EXT2_PG >= ip->size ||
        ext2_pg_find(ip, pgoff) || ext2_pg_ready(fs, ip, pgoff, &need) || !need)
      break;
    ext2_map_load(fs, need);
  }
  int rc = 0;
  if ((ip->di.i_mode & S_IFMT) != S_IFREG) {
    rc = -ENODEV;
  } else if (pgoff * EXT2_PG >= ip->size) {
    rc = -EFAULT;
  } else {
    ext2_pg_t *pg = ext2_pg_find(ip, pgoff);
    if (!pg && !ip->pg_hash) {
      ip->pg_hash = kzalloc(EXT2_PG_HASH * sizeof(ext2_pg_t *));
      if (!ip->pg_hash)
        rc = -ENOMEM;
    }
    if (!pg && rc == 0) {
      pg = kzalloc(sizeof(*pg));
      uint64_t ph = pg ? pmm_alloc_page() : 0;
      if (!pg || !ph) {
        kfree(pg);
        rc = -ENOMEM;
      } else {
        uint8_t *mem = phys_to_virt(ph);
        memset(mem, 0, EXT2_PG);
        // Como el fallo de un mmap privado: 256 KiB por adelantado (las paginas
        // vecinas de una biblioteca se piden enseguida; en USB cada viaje cuesta).
        if (ext2_read_data_x(fs, ip, ip->size, pgoff * EXT2_PG, EXT2_PG, mem, 63) < 0) {
          pmm_free_page(ph);
          kfree(pg);
          rc = -EIO; // SIGBUS, no una pagina de ceros
          goto out;
        }
        pg->pgoff = pgoff;
        pg->phys = ph;
        pg->next = ip->pages;
        ip->pages = pg;
        pg->hnext = ip->pg_hash[pgoff % EXT2_PG_HASH];
        ip->pg_hash[pgoff % EXT2_PG_HASH] = pg;
        ip->npages++;
        __atomic_fetch_add(&g_ext2_pg_count, 1, __ATOMIC_RELAXED);
      }
    }
    if (rc == 0)
      *phys_out = pg->phys;
  }
out:
  mutex_unlock(&fs->lock);
  return rc;
}

// Como get_page pero sin E/S ni asignacion: solo devuelve una pagina ya
// cacheada (fault-around del fallo de pagina).
static vfs_ops_t ext2_node_ops;
int ext2_is_node(vfs_node_t *node) { return node && node->ops == &ext2_node_ops; }

int ext2_peek_page(vfs_node_t *node, uint64_t pgoff, uint64_t *phys_out) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en || !phys_out || node->ops != &ext2_node_ops)
    return -ENOENT;
  if (!mutex_trylock(&en->fs->lock))
    return -EAGAIN;
  ext2_pg_t *pg = ext2_pg_find(en->ip, pgoff);
  int rc = -ENOENT;
  if (pg && pgoff * EXT2_PG < en->ip->size) {
    *phys_out = pg->phys;
    rc = 0;
  }
  mutex_unlock(&en->fs->lock);
  return rc;
}



// Fault-around con creacion: para las paginas [pgoff, pgoff+n) del fichero
// devuelve la fisica de cada una (0 si no existe o no se pudo), CREANDO las que
// falten con una sola toma del cerrojo. get_page ya trajo al bcache la ventana
// de 256 KiB; las que no esten alli se dejan (con el cerrojo no se lee del disco:
// los demas procesos lo esperarian). Antes solo se mapeaban
// las ya creadas y cada pagina de 4 KiB del binario (Electron: 224 MB) costaba
// su propio fallo (350 mil en un arranque de VS Code).
int ext2_get_pages_around(vfs_node_t *node, uint64_t pgoff, uint32_t n,
                          uint64_t *phys_out, int create) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en || !phys_out || n == 0 || node->ops != &ext2_node_ops)
    return -ENOENT;
  ext2_fs_t *fs = en->fs;
  ext2_ino_t *ip = en->ip;
  if (EXT2_PG % fs->bs)
    return -ENODEV;
  // Todas: las que quedan tras el final del fichero no se recorren.
  memset(phys_out, 0, n * sizeof(*phys_out));
  if (!mutex_trylock(&fs->lock))
    return -EAGAIN;
  int rc = 0;
  if ((ip->di.i_mode & S_IFMT) != S_IFREG)
    rc = -ENODEV;
  for (uint32_t i = 0; rc == 0 && i < n; i++) {
    uint64_t po = pgoff + i;
    if (po * EXT2_PG >= ip->size)
      break;
    ext2_pg_t *pg = ext2_pg_find(ip, po);
    uint32_t need;
    if (!pg && create && ext2_pg_ready(fs, ip, po, &need)) {
      if (!ip->pg_hash) {
        ip->pg_hash = kzalloc(EXT2_PG_HASH * sizeof(ext2_pg_t *));
        if (!ip->pg_hash)
          break;
      }
      pg = kzalloc(sizeof(*pg));
      uint64_t ph = pg ? pmm_alloc_page() : 0;
      if (!pg || !ph) {
        kfree(pg);
        break;
      }
      uint8_t *mem = phys_to_virt(ph);
      memset(mem, 0, EXT2_PG);
      if (ext2_read_data_x(fs, ip, ip->size, po * EXT2_PG, EXT2_PG, mem, 0) < 0) {
        pmm_free_page(ph);
        kfree(pg);
        break;
      }
      pg->pgoff = po;
      pg->phys = ph;
      pg->next = ip->pages;
      ip->pages = pg;
      pg->hnext = ip->pg_hash[po % EXT2_PG_HASH];
      ip->pg_hash[po % EXT2_PG_HASH] = pg;
      ip->npages++;
      __atomic_fetch_add(&g_ext2_pg_count, 1, __ATOMIC_RELAXED);
    }
    if (pg)
      phys_out[i] = pg->phys;
  }
  mutex_unlock(&fs->lock);
  return rc;
}

// ---------------------------------------------------------------------------
// Precarga de binarios grandes al mapearlos (Electron: 224 MB de `code`).
// Sin ella el arranque son miles de fallos de pagina con lecturas cortas y
// aleatorias (~40 s de ventana lenta en QEMU/USB). Un kthread lee el rango
// mapeado en bloques de 1 MiB, secuencialmente y SIN el cerrojo del FS, y solo
// con memoria de sobra; cada inodo se precarga una vez por arranque.
// ---------------------------------------------------------------------------
#define WARM_Q 16
#define WARM_MAX_BYTES (256ull << 20)
static struct { vfs_node_t *node; uint64_t off, len; } g_warm_q[WARM_Q];
static int g_warm_head, g_warm_tail, g_warm_started;
static spinlock_t g_warm_lock;
static completion_t g_warm_cv;

static int ext2_warmd(void *arg) {
  (void)arg;
  while (!kthread_should_stop()) {
    unsigned long fl = spin_lock_irqsave(&g_warm_lock);
    if (g_warm_head == g_warm_tail) {
      spin_unlock_irqrestore(&g_warm_lock, fl);
      wait_for_completion_timeout(&g_warm_cv, 1000);
      continue;
    }
    vfs_node_t *node = g_warm_q[g_warm_head].node;
    uint64_t off = g_warm_q[g_warm_head].off, len = g_warm_q[g_warm_head].len;
    g_warm_head = (g_warm_head + 1) % WARM_Q;
    spin_unlock_irqrestore(&g_warm_lock, fl);

    ext2_node_t *en = node->priv;
    if (en && en->ip) {
      ext2_fs_t *fs = en->fs;
      uint64_t end = off + len;
      for (uint64_t o = off & ~0xFFFFFull; o < end; o += (1u << 20)) {
        // Solo con RAM de sobra: no competir con los procesos por memoria.
        if (pmm_free_pages_count() < pmm_total_usable_pages() / 3)
          break;
        struct ext2_run runs[16];
        mutex_lock(&fs->lock);
        int nr = ext2_prefetch_collect_nl(fs, en->ip, o / fs->bs,
                                          (1u << 20) / fs->bs, runs, 16);
        mutex_unlock(&fs->lock);
        for (int i = 0; i < nr; i++)
          bc_readahead(fs->bdev, runs[i].pblk, runs[i].run, fs->bs);
      }
    }
    vfs_node_free(node);
  }
  return 0;
}

// Llamado por mmap de un fichero ext2 ejecutable/biblioteca grande.
void ext2_warm_mapping(vfs_node_t *node, uint64_t off, uint64_t len) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en || !en->ip || node->ops != &ext2_node_ops || len < (4u << 20))
    return;
  if (__atomic_exchange_n(&en->ip->warmed, 1, __ATOMIC_ACQ_REL))
    return; // ya precargado (o en cola) en este arranque
  if (len > WARM_MAX_BYTES)
    len = WARM_MAX_BYTES;
  if (!g_warm_started) {
    g_warm_started = 1;
    spin_init(&g_warm_lock);
    completion_init(&g_warm_cv);
    if (!kthread_run(ext2_warmd, NULL, "ext2-warmd"))
      return;
  }
  vfs_node_ref(node);
  unsigned long fl = spin_lock_irqsave(&g_warm_lock);
  int nt = (g_warm_tail + 1) % WARM_Q;
  if (nt == g_warm_head) {
    spin_unlock_irqrestore(&g_warm_lock, fl);
    vfs_node_free(node);
    __atomic_store_n(&en->ip->warmed, 0, __ATOMIC_RELEASE);
    return;
  }
  g_warm_q[g_warm_tail].node = node;
  g_warm_q[g_warm_tail].off = off;
  g_warm_q[g_warm_tail].len = len;
  g_warm_tail = nt;
  spin_unlock_irqrestore(&g_warm_lock, fl);
  complete(&g_warm_cv);
}

// Un proceso va a poder escribir en esta página (MAP_SHARED): desde ahora hay que
// volcarla (read, fsync, cierre). Se llama ANTES de darle el permiso.
void ext2_page_wnote(vfs_node_t *node, uint64_t pgoff) {
  ext2_node_t *en = node ? node->priv : NULL;
  if (!en || !en->ip || node->ops != &ext2_node_ops)
    return;
  mutex_lock(&en->fs->lock);
  ext2_pg_t *p = ext2_pg_find(en->ip, pgoff);
  if (p && !p->wr) {
    p->wr = 1;
    p->wnext = en->ip->wpages;
    en->ip->wpages = p;
  }
  mutex_unlock(&en->fs->lock);
}

// ---------------------------------------------------------------------------
// E3: rename y link
// ---------------------------------------------------------------------------
static int ext2_set_dotdot(ext2_fs_t *fs, ext2_ino_t *dir, uint32_t parent) {
  uint32_t pblk;
  int rc = ext2_dir_unindex(fs, dir);
  if (rc != 0)
    return rc;
  rc = ext2_imap(fs, dir, 0, &pblk);
  if (rc != 0)
    return rc;
  if (pblk == 0)
    return -EIO;
  bc_buf_t *b = bc_get(fs->bdev, pblk, fs->bs);
  if (!b)
    return -EIO;
  uint8_t *blk = bc_data(b);
  // "." ocupa rec_len bytes; ".." empieza justo después.
  uint16_t dot_rl;
  memcpy(&dot_rl, blk + 4, 2);
  if (dot_rl < 12u || (uint32_t)dot_rl + 12 > fs->bs || blk[dot_rl + 6] != 2 ||
      blk[dot_rl + 8] != '.' || blk[dot_rl + 9] != '.') {
    bc_put(b);
    return -EIO;
  }
  memcpy(blk + dot_rl, &parent, 4);
  ext2_dir_csum_set(fs, dir->ino, dir->di.i_generation, blk);
  bc_mark_dirty(b);
  bc_put(b);
  return 0;
}

// ¿`anc` es `dir` o un ancestro suyo? (sube por "..")
static int ext2_is_ancestor(ext2_fs_t *fs, uint32_t anc, uint32_t dir) {
  uint32_t cur = dir;
  for (int i = 0; i < 4096; i++) {
    if (cur == anc)
      return 1;
    if (cur == EXT2_ROOT_INO)
      return 0;
    ext2_inode_t di;
    if (ext2_read_inode(fs, cur, &di) != 0)
      return 1; // en duda, denegar
    uint32_t up;
    if (ext2_dir_find(fs, &di, ext2_file_size(fs, &di), "..", 2, &up) != 0)
      return 1;
    if (up == cur)
      return 0;
    cur = up;
  }
  return 1;
}

static int ext2_rename_op(vfs_node_t *sdvn, const char *sname,
                          vfs_node_t *ddvn, const char *dname) {
  ext2_node_t *sden = sdvn ? sdvn->priv : NULL, *dden = ddvn ? ddvn->priv : NULL;
  if (!sden || !dden || !sname || !dname)
    return -EINVAL;
  ext2_fs_t *fs = sden->fs;
  if (dden->fs != fs)
    return -EXDEV;
  size_t sl = strlen(sname), dl = strlen(dname);
  int rc = ext2_name_check(sname, sl);
  if (rc == 0)
    rc = ext2_name_check(dname, dl);
  if (rc != 0)
    return rc;
  if ((sl == 1 && sname[0] == '.') || (sl == 2 && sname[0] == '.' && sname[1] == '.') ||
      (dl == 1 && dname[0] == '.') || (dl == 2 && dname[0] == '.' && dname[1] == '.'))
    return -EBUSY; // como Linux
  ext2_ino_t *sp = sden->ip, *dp = dden->ip;

  mutex_lock(&fs->lock);
  ext2_ino_t *sip = NULL, *dip = NULL;
  rc = ext2_begin_write(fs);
  if (rc != 0)
    goto out;
  if ((sp->di.i_mode & S_IFMT) != S_IFDIR || (dp->di.i_mode & S_IFMT) != S_IFDIR) {
    rc = -ENOTDIR;
    goto out;
  }
  if (dp->di.i_links_count == 0) {
    rc = -ENOENT;
    goto out;
  }
  uint32_t sino, dino = 0;
  rc = ext2_dir_lookup(fs, sp, sname, sl, &sino);
  if (rc != 0)
    goto out;
  sip = ext2_iget(fs, sino);
  if (!sip) {
    rc = -EIO;
    goto out;
  }
  int sdir = (sip->di.i_mode & S_IFMT) == S_IFDIR;
  if (sip->di.i_flags & EXT2_PROTECT_FL) {
    rc = -EPERM;
    goto out;
  }
  int drc = ext2_dir_lookup(fs, dp, dname, dl, &dino);
  if (drc != 0 && drc != -ENOENT) {
    rc = drc;
    goto out;
  }
  int exists = (drc == 0);
  if (exists && dino == sino) // mismo fichero (p. ej. dos hard links): nada
    goto out;
  if (exists) {
    dip = ext2_iget(fs, dino);
    if (!dip) {
      rc = -EIO;
      goto out;
    }
    int ddir = (dip->di.i_mode & S_IFMT) == S_IFDIR;
    if (dip->di.i_flags & EXT2_PROTECT_FL) {
      rc = -EPERM;
      goto out;
    }
    if (sdir && !ddir) {
      rc = -ENOTDIR;
      goto out;
    }
    if (!sdir && ddir) {
      rc = -EISDIR;
      goto out;
    }
    if (ddir && !ext2_dir_is_empty(fs, dip)) {
      rc = -ENOTEMPTY;
      goto out;
    }
  }
  int moving_dir = sdir && sp != dp;
  if (moving_dir) {
    if (ext2_is_ancestor(fs, sino, dp->ino)) { // mover un dir dentro de sí mismo
      rc = -EINVAL;
      goto out;
    }
    if (dp->di.i_links_count >= EXT2_LINK_MAX && !(exists && dip)) {
      rc = -EMLINK;
      goto out;
    }
  }

  uint8_t ft = ext2_type_to_ft(sip->di.i_mode & S_IFMT);
  if (exists) {
    uint32_t rino;
    rc = ext2_dir_remove(fs, dp, dname, dl, &rino);
    if (rc != 0)
      goto out;
    if ((dip->di.i_mode & S_IFMT) == S_IFDIR) {
      dip->di.i_links_count = 0;
      if (dp->di.i_links_count > 2)
        dp->di.i_links_count--;
    } else if (dip->di.i_links_count > 0) {
      dip->di.i_links_count--;
    }
    dip->di.i_ctime = ext2_now();
    if (dip->di.i_links_count == 0)
      dip->di.i_dtime = ext2_now();
    ext2_ip_flush(fs, dip);
    if (dip->di.i_links_count == 0 && dip->refs > 1)
      ext2_orphan_add(fs, dip);
  }
  rc = ext2_dir_add(fs, dp, dname, dl, sino, ft);
  if (rc != 0)
    goto out; // (si dst existía, ya se quitó: fsck lo ve como inodo huérfano)
  uint32_t rino2;
  rc = ext2_dir_remove(fs, sp, sname, sl, &rino2);
  if (rc != 0)
    goto out;
  if (moving_dir) {
    ext2_set_dotdot(fs, sip, dp->ino);
    if (sp->di.i_links_count > 2)
      sp->di.i_links_count--;
    dp->di.i_links_count++;
    ext2_ip_flush(fs, sp);
    ext2_ip_flush(fs, dp);
  }
  sip->di.i_ctime = ext2_now();
  ext2_ip_flush(fs, sip);
out:
  if (dip)
    ext2_iput(fs, dip);
  if (sip)
    ext2_iput(fs, sip);
  mutex_unlock(&fs->lock);
  return rc;
}

static int ext2_link_op(vfs_node_t *dvn, const char *name, vfs_node_t *target) {
  ext2_node_t *den = dvn ? dvn->priv : NULL, *ten = target ? target->priv : NULL;
  if (!den || !ten || !name)
    return -EINVAL;
  ext2_fs_t *fs = den->fs;
  if (ten->fs != fs)
    return -EXDEV;
  size_t nl = strlen(name);
  int rc = ext2_name_check(name, nl);
  if (rc != 0)
    return rc;
  ext2_ino_t *dp = den->ip, *tip = ten->ip;
  mutex_lock(&fs->lock);
  rc = ext2_begin_write(fs);
  if (rc != 0)
    goto out;
  if ((dp->di.i_mode & S_IFMT) != S_IFDIR) {
    rc = -ENOTDIR;
    goto out;
  }
  if ((tip->di.i_mode & S_IFMT) == S_IFDIR) {
    rc = -EPERM;
    goto out;
  }
  if (tip->di.i_links_count == 0 || dp->di.i_links_count == 0) {
    rc = -ENOENT;
    goto out;
  }
  if (tip->di.i_flags & EXT2_PROTECT_FL) {
    rc = -EPERM;
    goto out;
  }
  if (tip->di.i_links_count >= EXT2_LINK_MAX) {
    rc = -EMLINK;
    goto out;
  }
  uint32_t tmp;
  rc = ext2_dir_lookup(fs, dp, name, nl, &tmp);
  if (rc == 0) {
    rc = -EEXIST;
    goto out;
  }
  if (rc != -ENOENT)
    goto out;
  rc = ext2_dir_add(fs, dp, name, nl, tip->ino,
                    ext2_type_to_ft(tip->di.i_mode & S_IFMT));
  if (rc != 0)
    goto out;
  tip->di.i_links_count++;
  tip->di.i_ctime = ext2_now();
  rc = ext2_ip_flush(fs, tip);
  ext2_refresh_vnode(target, tip);
out:
  mutex_unlock(&fs->lock);
  return rc;
}

static vfs_ops_t ext2_node_ops = {
    .read = ext2_node_read,
    .write = ext2_node_write,
    .open = ext2_node_open,
    .close = ext2_node_close,
    .create = ext2_create_op,
    .mkdir = ext2_mkdir_op,
    .unlink = ext2_unlink_op,
    .mknod = ext2_mknod_op,
    .truncate = ext2_node_truncate,
    .readdir = ext2_node_readdir,
    .readlink = ext2_node_readlink,
    .symlink = ext2_symlink_op,
    .rename = ext2_rename_op,
    .link = ext2_link_op,
    .utimes = ext2_utimes_op,
    .chmod = ext2_chmod_op,
    .chown = ext2_chown_op,
    .ioctl = ext2_node_ioctl,
    .fsync = ext2_fsync_op,
    .get_page = ext2_get_page_op,
};

// ---------------------------------------------------------------------------
// Montaje
// ---------------------------------------------------------------------------
// Comprobación ligera al montar: recuenta los bits libres de cada bitmap y los
// compara con los descriptores de grupo. Si difieren (típico tras un corte),
// los contadores en RAM se corrigen (statfs y la asignación dejan de
// fiarse de cifras viejas) y se marcan para escribirse al pasar a rw.
// Devuelve cuántos grupos discrepaban.
static uint32_t ext2_count_zero(const uint8_t *m, uint32_t nbits) {
  uint32_t z = 0, i = 0;
  for (; i + 8 <= nbits; i += 8) {
    uint32_t v = m[i / 8];
    v = v - ((v >> 1) & 0x55);
    v = (v & 0x33) + ((v >> 2) & 0x33);
    z += 8 - ((v + (v >> 4)) & 0x0F);
  }
  for (; i < nbits; i++)
    z += !bit_test(m, i);
  return z;
}

static uint32_t ext2_check(ext2_fs_t *fs) {
  uint32_t bad = 0, tb = 0, ti = 0;
  for (uint32_t g = 0; g < fs->ngroups; g++) {
    ext2_group_t *gr = &fs->groups[g];
    if (!gr->block_bitmap || !gr->inode_bitmap) {
      tb += gr->free_blocks;
      ti += gr->free_inodes;
      continue;
    }
    int diff = 0;
    bc_buf_t *b = bc_get(fs->bdev, gr->block_bitmap, fs->bs);
    if (b) {
      uint32_t n = ext2_group_nblocks(fs, g);
      if (n > fs->bs * 8)
        n = fs->bs * 8;
      uint32_t z = ext2_count_zero(bc_data(b), n);
      bc_put(b);
      if (z != gr->free_blocks) {
        LOG_WARN("[EXT2] %s: grupo %u: bloques libres %u, bitmap dice %u",
                 fs->bdev->name, g, gr->free_blocks, z);
        gr->free_blocks = z;
        diff = 1;
      }
    }
    b = bc_get(fs->bdev, gr->inode_bitmap, fs->bs);
    if (b) {
      uint32_t n = fs->inodes_per_group;
      if (n > fs->bs * 8)
        n = fs->bs * 8;
      uint32_t z = ext2_count_zero(bc_data(b), n);
      bc_put(b);
      if (z != gr->free_inodes) {
        LOG_WARN("[EXT2] %s: grupo %u: inodos libres %u, bitmap dice %u",
                 fs->bdev->name, g, gr->free_inodes, z);
        gr->free_inodes = z;
        diff = 1;
      }
    }
    bad += diff;
    tb += gr->free_blocks;
    ti += gr->free_inodes;
  }
  if (tb != fs->free_blocks || ti != fs->free_inodes) {
    if (bad || (fs->s_state & EXT2_STATE_VALID))
      LOG_WARN("[EXT2] %s: totales del superbloque (%u bloques, %u inodos "
               "libres) corregidos a %u/%u", fs->bdev->name, fs->free_blocks,
               fs->free_inodes, tb, ti);
    fs->free_blocks = tb;
    fs->free_inodes = ti;
  }
  return bad;
}

int ext2_mount(block_device_t *bdev, void **fs_priv_out) {
  if (!bdev || !fs_priv_out)
    return -EINVAL;
  const char *dn = bdev->name;
  uint32_t ss = bdev->sector_size;
  if (ss == 0 || ss > EXT2_MAX_BS)
    return -EINVAL;

  // Superbloque: 1024 bytes en el byte 1024.
  uint32_t first = 1024 / ss;
  uint32_t nsec = (1024 + ss - 1) / ss;
  if (nsec == 0)
    nsec = 1;
  uint8_t *raw = kmalloc((size_t)nsec * ss);
  if (!raw)
    return -ENOMEM;
  if (bdev_read(bdev, first, nsec, raw) != 0) {
    kfree(raw);
    return -EIO;
  }
  ext2_sb_t sb;
  memcpy(&sb, raw + (1024 - (size_t)first * ss), sizeof(sb));
  uint8_t sbraw[1024];
  memcpy(sbraw, raw + (1024 - (size_t)first * ss), sizeof(sbraw));
  kfree(raw);

  if (sb.s_magic != EXT2_MAGIC)
    return -EINVAL;
  if (sb.s_rev_level > 1) {
    LOG_ERR("[EXT2] %s: revisión %u no soportada", dn, sb.s_rev_level);
    return -EINVAL;
  }
  uint32_t compat = 0, incompat = 0, ro_compat = 0;
  uint32_t isz = EXT2_GOOD_OLD_INODE_SIZE, first_ino = EXT2_GOOD_OLD_FIRST_INO;
  if (sb.s_rev_level == 1) {
    compat = sb.s_feature_compat;
    incompat = sb.s_feature_incompat;
    ro_compat = sb.s_feature_ro_compat;
    isz = sb.s_inode_size;
    first_ino = sb.s_first_ino;
  }
  if (incompat & EXT2_FEATURE_INCOMPAT_RECOVER)
    LOG_WARN("[EXT2] %s: el journal necesita recuperación: se lee sin "
             "reproducirlo (solo lectura; ejecuta e2fsck)", dn);
  if (incompat & ~EXT2_INCOMPAT_SUPPORTED) {
    LOG_ERR("[EXT2] %s: features incompatibles no soportadas 0x%x "
            "(meta_bg/mmp/inline_data/encrypt...)",
            dn, incompat & ~EXT2_INCOMPAT_SUPPORTED);
    return -EINVAL;
  }
  uint16_t desc_size = 0;
  uint32_t blocks_hi = 0;
  memcpy(&desc_size, sbraw + 254, 2);
  memcpy(&blocks_hi, sbraw + 336, 4);
  uint32_t gdsz = sizeof(ext2_gd_t);
  if (incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
    if (desc_size < 64 || desc_size > 1024 || (desc_size & (desc_size - 1))) {
      LOG_ERR("[EXT2] %s: tamaño de descriptor de grupo inválido (%u)", dn,
              desc_size);
      return -EINVAL;
    }
    gdsz = desc_size;
    if (blocks_hi) {
      LOG_ERR("[EXT2] %s: FS de más de 2^32 bloques no soportado", dn);
      return -EINVAL;
    }
  }
  if (sb.s_log_block_size > 2) {
    LOG_ERR("[EXT2] %s: bloque de %u bytes no soportado (máx 4096)", dn,
            1024u << (sb.s_log_block_size > 20 ? 20 : sb.s_log_block_size));
    return -EINVAL;
  }
  uint32_t bs = 1024u << sb.s_log_block_size;
  if (bs < ss || (bs % ss)) {
    LOG_ERR("[EXT2] %s: bloque %u incompatible con sectores de %u", dn, bs, ss);
    return -EINVAL;
  }
  if (isz < EXT2_GOOD_OLD_INODE_SIZE || isz > bs || (isz & (isz - 1)) ||
      first_ino < 2) {
    LOG_ERR("[EXT2] %s: tamaño de inodo/first_ino inválidos (%u/%u)", dn, isz,
            first_ino);
    return -EINVAL;
  }
  uint32_t fdb = (bs == 1024) ? 1 : 0;
  if (sb.s_first_data_block != fdb || sb.s_blocks_per_group == 0 ||
      sb.s_blocks_per_group > 8 * bs || sb.s_inodes_per_group == 0 ||
      sb.s_inodes_per_group > 8 * bs || sb.s_blocks_count <= fdb ||
      sb.s_inodes_count == 0) {
    LOG_ERR("[EXT2] %s: geometría inválida", dn);
    return -EINVAL;
  }
  uint64_t dev_blocks = bdev_size_bytes(bdev) / bs;
  if (sb.s_blocks_count > dev_blocks) {
    LOG_ERR("[EXT2] %s: el FS (%u bloques) es mayor que el dispositivo (%llu)",
            dn, sb.s_blocks_count, (unsigned long long)dev_blocks);
    return -EINVAL;
  }
  uint32_t ngroups =
      (sb.s_blocks_count - fdb + sb.s_blocks_per_group - 1) / sb.s_blocks_per_group;
  if (ngroups == 0 || (uint64_t)ngroups * sb.s_inodes_per_group < sb.s_inodes_count ||
      (uint64_t)(ngroups - 1) * sb.s_inodes_per_group >= sb.s_inodes_count) {
    LOG_ERR("[EXT2] %s: nº de inodos incoherente con los grupos", dn);
    return -EINVAL;
  }
  uint32_t gd_per_blk = bs / gdsz;
  uint32_t gdt_blocks = (ngroups + gd_per_blk - 1) / gd_per_blk;
  if (fdb + 1 + gdt_blocks > sb.s_blocks_count)
    return -EINVAL;

  ext2_fs_t *fs = kzalloc(sizeof(*fs));
  if (!fs)
    return -ENOMEM;
  fs->groups = kzalloc((size_t)ngroups * sizeof(ext2_group_t));
  if (!fs->groups) {
    kfree(fs);
    return -ENOMEM;
  }
  mutex_init(&fs->lock);
  fs->bdev = bdev;
  fs->bs = bs;
  fs->log_bs = sb.s_log_block_size;
  fs->inodes_count = sb.s_inodes_count;
  fs->blocks_count = sb.s_blocks_count;
  fs->r_blocks_count = sb.s_r_blocks_count;
  fs->free_blocks = sb.s_free_blocks_count;
  fs->free_inodes = sb.s_free_inodes_count;
  fs->first_data_block = fdb;
  fs->blocks_per_group = sb.s_blocks_per_group;
  fs->inodes_per_group = sb.s_inodes_per_group;
  fs->inode_size = isz;
  fs->first_ino = first_ino;
  fs->ngroups = ngroups;
  fs->compat = compat;
  fs->incompat = incompat;
  fs->ro_compat = ro_compat;
  memcpy(&fs->journal_ino, sbraw + 224, 4);
  memcpy(fs->hash_seed, sbraw + 0xEC, 16);
  {
    uint32_t sflags;
    memcpy(&sflags, sbraw + 0x160, 4);
    fs->hash_unsigned = (sflags & 2) ? 1 : 0;
    fs->dx_ok = 1;
  }
  fs->filetype = (incompat & EXT2_FEATURE_INCOMPAT_FILETYPE) != 0;

  uint32_t itable_blocks =
      (uint32_t)(((uint64_t)sb.s_inodes_per_group * isz + bs - 1) / bs);
  uint32_t bad_groups = 0;
  for (uint32_t g = 0; g < ngroups; g++) {
    uint32_t gb = fdb + 1 + g / gd_per_blk;
    bc_buf_t *b = bc_get(bdev, gb, bs);
    if (!b) {
      kfree(fs->groups);
      kfree(fs);
      return -EIO;
    }
    ext2_gd_t gd;
    const uint8_t *gp = (uint8_t *)bc_data(b) + (size_t)(g % gd_per_blk) * gdsz;
    memcpy(&gd, gp, sizeof(gd));
    uint8_t raw[64] = {0};
    memcpy(raw, gp, gdsz < 64 ? gdsz : 64);
    uint32_t hi_ptrs = 0;
    if (gdsz >= 64) { // 64bit: mitades altas (solo se admiten FS < 2^32 bloques)
      uint32_t h0, h1, h2;
      memcpy(&h0, gp + 0x20, 4);
      memcpy(&h1, gp + 0x24, 4);
      memcpy(&h2, gp + 0x28, 4);
      hi_ptrs = h0 | h1 | h2;
    }
    bc_put(b);
    if (hi_ptrs) {
      bad_groups++;
      continue;
    }
    ext2_group_t *gr = &fs->groups[g];
    if (gd.bg_inode_table >= fdb && gd.bg_inode_table < sb.s_blocks_count &&
        (uint64_t)gd.bg_inode_table + itable_blocks <= sb.s_blocks_count)
      gr->inode_table = gd.bg_inode_table;
    else
      bad_groups++;
    if (gd.bg_block_bitmap >= fdb && gd.bg_block_bitmap < sb.s_blocks_count &&
        gd.bg_inode_bitmap >= fdb && gd.bg_inode_bitmap < sb.s_blocks_count) {
      gr->block_bitmap = gd.bg_block_bitmap;
      gr->inode_bitmap = gd.bg_inode_bitmap;
    } else if (gr->inode_table) {
      bad_groups++;
    }
    gr->free_blocks = gd.bg_free_blocks_count;
    gr->free_inodes = gd.bg_free_inodes_count;
    gr->used_dirs = gd.bg_used_dirs_count;
    gr->flags = gd.bg_pad;
    {
      uint16_t iu;
      memcpy(&iu, raw + 0x1C, 2);
      gr->itable_unused = iu;
    }
    if (gdsz >= 64) {
      uint16_t hb, hi, hd, hu;
      memcpy(&hb, raw + 0x2C, 2);
      memcpy(&hi, raw + 0x2E, 2);
      memcpy(&hd, raw + 0x30, 2);
      memcpy(&hu, raw + 0x32, 2);
      gr->itable_unused |= (uint32_t)hu << 16;
      gr->free_blocks |= (uint32_t)hb << 16;
      gr->free_inodes |= (uint32_t)hi << 16;
      gr->used_dirs |= (uint32_t)hd << 16;
    }
  }
  // Los totales del superbloque van con retraso mientras esta montado (el journal solo
  // lleva los de cada grupo): como Linux, al montar mandan los grupos.
  if (!bad_groups) {
    uint64_t tb = 0, ti = 0;
    for (uint32_t g = 0; g < ngroups; g++) {
      tb += fs->groups[g].free_blocks;
      ti += fs->groups[g].free_inodes;
    }
    if (tb <= sb.s_blocks_count && ti <= sb.s_inodes_count) {
      fs->free_blocks = (uint32_t)tb;
      fs->free_inodes = (uint32_t)ti;
    }
  }
  fs->itable_blocks = itable_blocks;
  fs->gdsz = gdsz;
  fs->gdt_blocks = gdt_blocks;
  {
    uint16_t rg;
    memcpy(&rg, sbraw + 0xCE, 2);
    fs->resgdt = rg;
  }
  fs->csum = (ro_compat & EXT4_RO_COMPAT_METADATA_CSUM) != 0;
  if (fs->csum)
    fs->csum_seed = ext4_crc32c(~0u, sbraw + 0x68, 16);
  fs->bad_groups = bad_groups;
  fs->s_state = sb.s_state;
  fs->rev1 = sb.s_rev_level == 1;

  // La raíz debe ser un directorio legible.
  ext2_inode_t root;
  if (ext2_read_inode(fs, EXT2_ROOT_INO, &root) != 0 ||
      (root.i_mode & S_IFMT) != S_IFDIR) {
    LOG_ERR("[EXT2] %s: inodo raíz ilegible o no es un directorio", dn);
    bc_invalidate_dev(bdev);
    kfree(fs->groups);
    kfree(fs);
    return -EINVAL;
  }

  fs->jn_ok = (compat & EXT2_FEATURE_COMPAT_HAS_JOURNAL) ? ext2_jnl_probe_fs(fs) : 0;
  LOG_INFO("[EXT2] montado %s: rev %u, bloque %u B, %u grupos, "
           "%u inodos de %u B, features c/i/ro=0x%x/0x%x/0x%x%s%s",
           dn, sb.s_rev_level, bs, ngroups, fs->inodes_count, isz, compat,
           incompat, ro_compat,
           (sb.s_state & EXT2_STATE_VALID) ? "" : " [NO DESMONTADO LIMPIO]",
           (compat & EXT2_FEATURE_COMPAT_HAS_JOURNAL) ? " [ext3 con journal]"
                                                      : "");
  if (bad_groups)
    LOG_WARN("[EXT2] %s: %u grupos con tabla de inodos inválida (ignorados)",
             dn, bad_groups);
  // ext4/uninit_bg: los bitmaps pueden no estar inicializados en disco, asi que
  // no se recuentan (el FS se monta solo para lectura de todos modos).
  if (!(incompat & ~EXT2_FEATURE_INCOMPAT_FILETYPE) &&
      !(ro_compat & ~EXT2_RO_COMPAT_RW_OK))
    fs->counts_fixed = ext2_check(fs);
  else
    LOG_INFO("[EXT2] %s: FS tipo ext4 (incompat=0x%x ro=0x%x): solo lectura",
             dn, incompat, ro_compat);
  *fs_priv_out = fs;
  return 0;
}

// ---------------------------------------------------------------------------
// Escritura: habilitar, sincronizar, desmontar
// ---------------------------------------------------------------------------
static int g_flushd_started;
static completion_t g_flushd_cv;
static int g_flushd_kick;
static void ext2_kick_flushd_for(int what) {
  if (g_flushd_started &&
      !(__atomic_fetch_or(&g_flushd_kick, what, __ATOMIC_ACQ_REL) & what))
    complete(&g_flushd_cv);
}
static void ext2_kick_flushd(void) { ext2_kick_flushd_for(KICK_ALL); }
#define EXT2_MAX_RW 8
static ext2_fs_t *g_rw_fs[EXT2_MAX_RW];
static mutex_t g_rw_lock; // orden: g_rw_lock -> fs->lock
static int g_rw_lock_init;

static void ext2_rw_register(ext2_fs_t *fs, int add) {
  if (!g_rw_lock_init) {
    mutex_init(&g_rw_lock);
    g_rw_lock_init = 1;
  }
  mutex_lock(&g_rw_lock);
  for (int i = 0; add && i < EXT2_MAX_RW; i++)
    if (g_rw_fs[i] == fs) {
      mutex_unlock(&g_rw_lock);
      return; // ya registrado
    }
  for (int i = 0; i < EXT2_MAX_RW; i++) {
    if (add && !g_rw_fs[i]) {
      g_rw_fs[i] = fs;
      break;
    }
    if (!add && g_rw_fs[i] == fs)
      g_rw_fs[i] = NULL;
  }
  mutex_unlock(&g_rw_lock);
}

// Vuelca la caché cada pocos segundos para acotar lo que se pierde si se va la
// luz y libera lo diferido. El estado "limpio" NO se marca aquí: solo en
// sync/umount.
static int ext2_flushd(void *arg) {
  (void)arg;
  // Cuanto pueden esperar los metadatos ya confirmados para ir a su sitio
  // (ext2.home=<s>; las pruebas de cortes usan 1).
  uint64_t home_s = 30;
  char v[8];
  g_burst = cmdline_get("ext2.burst", v, sizeof(v)) && v[0] == '1';
  if (cmdline_get("ext2.home", v, sizeof(v))) {
    home_s = 0;
    for (const char *p = v; *p >= '0' && *p <= '9'; p++)
      home_s = home_s * 10 + (uint64_t)(*p - '0');
  }
  uint64_t next = sched_get_ticks() + 5000;
  while (!kthread_should_stop()) {
    uint64_t now = sched_get_ticks();
    if (now < next)
      wait_for_completion_timeout(&g_flushd_cv, next - now);
    int kick = __atomic_exchange_n(&g_flushd_kick, 0, __ATOMIC_ACQ_REL);
    int all = (kick & KICK_ALL) || sched_get_ticks() >= next;
    if (all)
      next = sched_get_ticks() + 5000;
    mutex_lock(&g_rw_lock);
    for (int i = 0; i < EXT2_MAX_RW; i++) {
      ext2_fs_t *fs = g_rw_fs[i];
      if (!fs)
        continue;
      if (!all) {
        bc_sync_ordered_dev(fs->bdev);
        continue;
      }
      // El grueso va antes y cediendo el turno: quien guarda un fichero no espera
      // a los datos de los demas.
      bc_sync_data_dev(fs->bdev);
      ext2_flush_unlocked(fs, 0);
      bc_home_writeback(fs->bdev, home_s * 1000000000ull);
    }
    mutex_unlock(&g_rw_lock);
    if (all)
      bc_sync_all();
  }
  return 0;
}

// Como el ext2 de Linux: avisa si toca revisar el FS (no impide montar).
static void ext2_mnt_warn(ext2_fs_t *fs) {
  uint32_t blk = 1024 / fs->bs, off = 1024 % fs->bs;
  bc_buf_t *b = bc_get(fs->bdev, blk, fs->bs);
  if (!b)
    return;
  ext2_sb_t sb;
  memcpy(&sb, (uint8_t *)bc_data(b) + off, sizeof(sb));
  bc_put(b);
  if (sb.s_max_mnt_count > 0 && (int)sb.s_mnt_count >= sb.s_max_mnt_count)
    LOG_WARN("[EXT2] %s: %u montajes desde la última comprobación (máx. %d): "
             "conviene ejecutar e2fsck en el host", fs->bdev->name,
             sb.s_mnt_count, sb.s_max_mnt_count);
  uint32_t now = ext2_now();
  if (sb.s_checkinterval && sb.s_lastcheck &&
      now > sb.s_lastcheck + sb.s_checkinterval)
    LOG_WARN("[EXT2] %s: pasó el intervalo de comprobación: conviene ejecutar "
             "e2fsck en el host", fs->bdev->name);
}

// ¿El grupo `g` lleva copia del superbloque y de la GDT? (sparse_super)
static int ext2_group_has_super(const ext2_fs_t *fs, uint32_t g) {
  if (!(fs->ro_compat & EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER) || g <= 1)
    return 1;
  for (uint32_t b = 3; b <= 7; b += 2) {
    uint64_t x = b;
    while (x < g)
      x *= b;
    if (x == g)
      return 1;
  }
  return 0;
}

// metadata_csum: los grupos marcados INODE_UNINIT/BLOCK_UNINIT no tienen el
// bitmap en disco. Los materializamos antes de escribir para poder asignar.
static void ext2_init_uninit_groups(ext2_fs_t *fs) {
  if (!fs->csum)
    return;
  for (uint32_t g = 0; g < fs->ngroups; g++) {
    ext2_group_t *gr = &fs->groups[g];
    if (!(gr->flags & 3))
      continue;
    if ((gr->flags & 1) && gr->inode_bitmap) {
      bc_buf_t *b = bc_get_new(fs->bdev, gr->inode_bitmap, fs->bs);
      if (b) {
        uint8_t *im = bc_data(b);
        memset(im, 0, fs->bs);
        for (uint32_t i = fs->inodes_per_group; i < fs->bs * 8; i++)
          bit_set(im, i);
        bc_mark_dirty(b);
        bc_put(b);
      }
      gr->itable_unused = fs->inodes_per_group;
    }
    if ((gr->flags & 2) && gr->block_bitmap) {
      bc_buf_t *b = bc_get_new(fs->bdev, gr->block_bitmap, fs->bs);
      if (b) {
        uint8_t *m = bc_data(b);
        memset(m, 0, fs->bs);
        uint32_t first = ext2_group_first(fs, g), nb = ext2_group_nblocks(fs, g);
        uint32_t meta = ext2_group_has_super(fs, g) ? 1 + fs->gdt_blocks + fs->resgdt : 0;
        for (uint32_t i = 0; i < meta && i < nb; i++)
          bit_set(m, i);
        uint32_t rngs[3][2] = {{gr->block_bitmap, 1}, {gr->inode_bitmap, 1},
                               {gr->inode_table, fs->itable_blocks}};
        for (int r = 0; r < 3; r++)
          for (uint32_t i = 0; i < rngs[r][1]; i++) {
            uint32_t x = rngs[r][0] + i;
            if (x >= first && x < first + nb)
              bit_set(m, x - first);
          }
        for (uint32_t i = nb; i < fs->bs * 8; i++)
          bit_set(m, i);
        bc_mark_dirty(b);
        bc_put(b);
      }
    }
    gr->flags &= (uint16_t)~3u;
    ext2_gd_write(fs, g);
  }
}

// Pasa el FS a escribible si es seguro. Con el mutex tomado.
static int ext2_set_rw_locked(ext2_fs_t *fs) {
  const char *dn = fs->bdev->name;
  if (fs->rw)
    return 0;
  if (fs->bdev->is_read_only) {
    LOG_WARN("[EXT2] %s: dispositivo de solo lectura", dn);
    return -EROFS;
  }
  if (!(fs->s_state & EXT2_STATE_VALID) && !fs->jn_ok) {
    LOG_WARN("[EXT2] %s: no se desmontó limpio: solo lectura (ejecuta e2fsck "
             "en el host)", dn);
    return -EROFS;
  }
  if (fs->s_state & EXT2_STATE_ERROR) {
    LOG_WARN("[EXT2] %s: el FS tiene errores registrados: solo lectura", dn);
    return -EROFS;
  }
  if (fs->incompat & ~EXT2_INCOMPAT_RW_OK) {
    LOG_WARN("[EXT2] %s: FS ext4/con journal pendiente (incompat=0x%x): solo "
             "lectura", dn, fs->incompat & ~EXT2_INCOMPAT_RW_OK);
    return -EROFS;
  }
  if ((fs->compat & ~EXT2_COMPAT_RW_OK) || (fs->ro_compat & ~EXT2_RO_COMPAT_RW_OK)) {
    LOG_WARN("[EXT2] %s: features no soportadas para escribir (c=0x%x ro=0x%x): "
             "solo lectura", dn, fs->compat & ~EXT2_COMPAT_RW_OK,
             fs->ro_compat & ~EXT2_RO_COMPAT_RW_OK);
    return -EROFS;
  }
  if (fs->bad_groups) {
    LOG_WARN("[EXT2] %s: %u grupos con metadatos inválidos: solo lectura", dn,
             fs->bad_groups);
    ext2_mark_error(fs); // que el siguiente arranque lo repare
    if (ext2_sb_store(fs, 0) == 0)
      (void)bc_sync_dev(fs->bdev);
    return -EROFS;
  }
  bc_set_fs(fs->bdev, &fs->lock, ext2_gd_flush, fs);
  if (fs->jn_ok && ext2_jnl_open(fs) != 0) {
    LOG_WARN("[EXT2] %s: no se pudo abrir el journal: se escribe sin él", dn);
    if (!(fs->s_state & EXT2_STATE_VALID))
      return -EROFS;
  }
  ext2_init_uninit_groups(fs);
  ext2_mnt_warn(fs);
  fs->rw = 1;
  fs->disk_clean = 1;
  fs->mnt_pending = 1;
  int rc = ext2_sb_commit(fs, 0); // sucio a disco antes de tocar nada
  if (rc != 0) {
    fs->rw = 0;
    ext2_jnl_close(fs);
    return -EIO;
  }
  if (!g_flushd_started) {
    completion_init(&g_flushd_cv);
    g_flushd_started = 1;
    if (!kthread_run(ext2_flushd, NULL, "ext2-flushd")) {
      g_flushd_started = 0;
      LOG_WARN("[EXT2] sin hilo de volcado periódico (solo en sync/umount)");
    }
  }
  if (fs->counts_fixed) { // persistir lo que corrigió ext2_check()
    for (uint32_t g = 0; g < fs->ngroups; g++)
      ext2_gd_write(fs, g);
    fs->counts_fixed = 0;
  }
  LOG_INFO("[EXT2] %s: montado para lectura/escritura", dn);
  return 0;
}

// Todo a disco y, si estaba escribible, marca el FS como limpio.
static int ext2_flush_clean_locked2(ext2_fs_t *fs) {
  if (!fs->rw)
    return bc_sync_dev(fs->bdev) == 0 ? 0 : -EIO;
  ext2_pg_sync_all(fs); // páginas mmap
  ext2_commit_frees(fs); // liberaciones diferidas (con su barrera)
  int rc = bc_sync_dev(fs->bdev); // datos y metadatos primero
  if (rc != 0)
    return -EIO;
  if (bc_checkpoint(fs->bdev) != 0)
    return -EIO;
  rc = ext2_sb_commit(fs, 1); // contadores del superbloque + VALID
  if (rc == 0)
    rc = bc_checkpoint(fs->bdev); // limpio = journal vacio
  return rc == 0 ? 0 : -EIO;
}

static int ext2_flush_clean_locked(ext2_fs_t *fs) {
  int idle = bc_fs_idle(fs->bdev, 1), rc = ext2_flush_clean_locked2(fs);
  bc_fs_idle(fs->bdev, idle);
  return rc;
}

int g_ext2_final_sync; // apagado en marcha (power.c)
static int ext2_sync_op(void *fs_priv) {
  ext2_fs_t *fs = fs_priv;
  if (!fs)
    return -EINVAL;
  // Con journal, lo confirmado ya es recuperable: no hace falta marcar el FS como
  // limpio (y volver a marcarlo sucio con la siguiente escritura) en cada sync.
  int rc0 = ext2_flush_unlocked(fs, 1);
  // sync(2) deja ademas cada cosa en su sitio: quien lea el disco sin pasar por
  // el journal (un cargador de arranque) lo ve al dia.
  if (rc0 == 0 && fs->jn)
    rc0 = bc_checkpoint(fs->bdev);
  if (fs->jn && !g_ext2_final_sync)
    return rc0 == 0 ? 0 : -EIO;
  mutex_lock(&fs->lock);
  int rc = ext2_flush_clean_locked(fs);
  mutex_unlock(&fs->lock);
  return rc;
}

// Garantiza /lost+found (e2fsck lo necesita para reconectar inodos). Sin el
// mutex tomado: crea el directorio con la misma ruta que mkdir.
static void ext2_ensure_lostfound(ext2_fs_t *fs) {
  static const char name[] = "lost+found";
  mutex_lock(&fs->lock);
  ext2_ino_t *root = fs->rw ? ext2_iget(fs, EXT2_ROOT_INO) : NULL;
  if (!root) {
    mutex_unlock(&fs->lock);
    return;
  }
  uint32_t tmp;
  int rc = ext2_dir_lookup(fs, root, name, sizeof(name) - 1, &tmp);
  mutex_unlock(&fs->lock);
  if (rc == -ENOENT) {
    vfs_node_t *dn = kzalloc(sizeof(*dn));
    ext2_node_t *en = kzalloc(sizeof(*en));
    if (dn && en) {
      en->fs = fs;
      en->ino = EXT2_ROOT_INO;
      en->ip = root;
      dn->priv = en;
      rc = ext2_new_inode_op(dn, name, S_IFDIR | 0700, 0, NULL);
      LOG_INFO("[EXT2] %s: lost+found %s", fs->bdev->name,
               rc == 0 ? "creado" : "no se pudo crear");
    }
    kfree(dn);
    kfree(en);
  }
  mutex_lock(&fs->lock);
  ext2_iput(fs, root);
  mutex_unlock(&fs->lock);
}

int ext2_remount(void *fs_priv, int rw) {
  ext2_fs_t *fs = fs_priv;
  if (!fs)
    return -EINVAL;
  mutex_lock(&fs->lock);
  int rc = 0;
  if (rw) {
    rc = ext2_set_rw_locked(fs);
  } else if (fs->rw) {
    rc = ext2_flush_clean_locked(fs);
    if (rc == 0) {
      fs->rw = 0;
      ext2_jnl_close(fs);
    }
  }
  int now_rw = fs->rw;
  mutex_unlock(&fs->lock);
  if (rc == 0) {
    ext2_rw_register(fs, now_rw);
    if (now_rw)
      ext2_ensure_lostfound(fs);
  }
  return rc;
}

void ext2_umount(void *fs_priv) {
  ext2_fs_t *fs = fs_priv;
  if (!fs)
    return;
  ext2_rw_register(fs, 0); // el hilo de volcado ya no lo toca
  // Nodos aun vivos (p. ej. el hilo de /data/aurora.log entre lookup y
  // write): se les da un momento para soltarlos antes de liberar el FS.
  for (int i = 0; i < 2000; i++) {
    int busy = 0;
    mutex_lock(&fs->lock);
    for (ext2_ino_t *n = fs->icache; n; n = n->next)
      if (n->refs > 0)
        busy = 1;
    mutex_unlock(&fs->lock);
    if (!busy)
      break;
    sched_yield();
  }
  mutex_lock(&fs->lock);
  if (ext2_flush_clean_locked(fs) != 0)
    LOG_ERR("[EXT2] %s: error al volcar en el desmontaje (el FS queda sucio)",
            fs->bdev->name);
  ext2_jnl_close(fs);
  if (fs->icache)
    LOG_WARN("[EXT2] %s: inodos con referencias al desmontar", fs->bdev->name);
  ext2_idle_trim(fs, 0);
  mutex_unlock(&fs->lock);
  bc_set_fs(fs->bdev, NULL, NULL, NULL);
  bc_invalidate_dev(fs->bdev);
  while (fs->icache) {
    ext2_ino_t *n = fs->icache;
    ext2_ino_unlink(&fs->icache, NULL, n);
    ext2_ino_free(fs, n);
  }
  kfree(fs->pend_blk);
  kfree(fs->pend_ino);
  if (fs->dx_walks)
    LOG_INFO("[EXT2] %s: htree: %llu búsquedas por índice (%llu aciertos)",
             fs->bdev->name, (unsigned long long)fs->dx_walks,
             (unsigned long long)fs->dx_hits);
  kfree(fs->ihash);
  for (uint32_t g = 0; fs->groups && g < fs->ngroups; g++)
    kfree(fs->groups[g].busy);
  kfree(fs->groups);
  kfree(fs);
}

const void *ext2_sb_of(const vfs_node_t *n) {
  if (!n || n->fs != &ext2_fs_ops)
    return NULL;
  const ext2_node_t *en = (const ext2_node_t *)n->priv;
  return en ? (const void *)en->fs : NULL;
}

static vfs_fs_ops_t ext2_fs_ops = {
    .lookup = ext2_lookup,
    .statfs = ext2_statfs,
    .name = "ext2",
    .umount = ext2_umount,
    .sync = ext2_sync_op,
};

// fstat: lo que haya cambiado en el inodo desde que se abrio.
void ext2_refresh_node(vfs_node_t *n) {
  ext2_node_t *en = n && n->ops == &ext2_node_ops ? n->priv : NULL;
  if (en && en->ip)
    ext2_refresh_vnode(n, en->ip);
}

vfs_fs_ops_t *ext2_get_vfs_ops(void) {
  return &ext2_fs_ops;
}

int ext2_read_label(block_device_t *bdev, char out[17]) {
  if (!bdev || !out || bdev->sector_size == 0 || bdev->sector_size > EXT2_MAX_BS)
    return -EINVAL;
  uint32_t ss = bdev->sector_size, first = 1024 / ss;
  uint32_t nsec = (1024 + ss - 1) / ss;
  uint8_t *raw = kmalloc((size_t)(nsec ? nsec : 1) * ss);
  if (!raw)
    return -ENOMEM;
  int rc = bdev_read(bdev, first, nsec ? nsec : 1, raw) == 0 ? 0 : -EIO;
  if (rc == 0) {
    ext2_sb_t sb;
    memcpy(&sb, raw + (1024 - (size_t)first * ss), sizeof(sb));
    if (sb.s_magic != EXT2_MAGIC)
      rc = -EINVAL;
    else {
      memcpy(out, sb.s_volume_name, 16);
      out[16] = '\0';
    }
  }
  kfree(raw);
  return rc;
}


// ---------------------------------------------------------------------------
// E9.1: reproducción del journal (jbd2) al montar para escritura
// ---------------------------------------------------------------------------
#define JBD2_MAGIC 0xC03B3998u
#define JBD2_DESC 1
#define JBD2_COMMIT 2
#define JBD2_SB_V1 3
#define JBD2_SB_V2 4
#define JBD2_REVOKE 5
#define JBD2_INC_REVOKE 0x1u
#define JBD2_INC_64BIT 0x2u
#define JBD2_INC_CSUM_V2 0x8u
#define JBD2_INC_CSUM_V3 0x10u
#define JBD2_INC_FAST_COMMIT 0x20u
#define JBD2_TAG_ESCAPE 1u
#define JBD2_TAG_SAME_UUID 2u
#define JBD2_TAG_DELETED 4u
#define JBD2_TAG_LAST 8u
#define EXT4_FEATURE_RO_COMPAT_METADATA_CSUM 0x0400u

static uint32_t be32(const uint8_t *p) {
  return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void put_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

// CRC-32C (Castagnoli) en bruto, como crc32c_le() de Linux: sin inversiones.
static uint32_t g_crc32c_tab[8][256]; // sin SSE4.2: 8 bytes por vuelta
static int g_crc32c_init; // 1 = tablas, 2 = instruccion crc32
static uint32_t ext4_crc32c(uint32_t crc, const void *buf, size_t len) {
  int mode = __atomic_load_n(&g_crc32c_init, __ATOMIC_ACQUIRE);
  if (!mode) {
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++)
        c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
      g_crc32c_tab[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++)
      for (int k = 1; k < 8; k++)
        g_crc32c_tab[k][i] = g_crc32c_tab[0][g_crc32c_tab[k - 1][i] & 0xFF] ^
                             (g_crc32c_tab[k - 1][i] >> 8);
    uint32_t a = 1, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    mode = (c >> 20) & 1 ? 2 : 1;
    __atomic_store_n(&g_crc32c_init, mode, __ATOMIC_RELEASE);
  }
  const uint8_t *p = buf;
  if (mode == 2) {
    uint64_t c = crc;
    for (; len >= 8; len -= 8, p += 8)
      __asm__("crc32q %1, %0" : "+r"(c) : "m"(*(const uint64_t *)(const void *)p));
    crc = (uint32_t)c;
    for (; len; len--, p++)
      __asm__("crc32b %1, %0" : "+r"(crc) : "m"(*p));
    return crc;
  }
  for (; len >= 8; len -= 8, p += 8) {
    uint64_t v;
    memcpy(&v, p, 8);
    v ^= crc;
    crc = g_crc32c_tab[7][v & 0xFF] ^ g_crc32c_tab[6][(v >> 8) & 0xFF] ^
          g_crc32c_tab[5][(v >> 16) & 0xFF] ^ g_crc32c_tab[4][(v >> 24) & 0xFF] ^
          g_crc32c_tab[3][(v >> 32) & 0xFF] ^ g_crc32c_tab[2][(v >> 40) & 0xFF] ^
          g_crc32c_tab[1][(v >> 48) & 0xFF] ^ g_crc32c_tab[0][v >> 56];
  }
  while (len--)
    crc = g_crc32c_tab[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
  return crc;
}

typedef struct {
  ext2_fs_t *fs;
  ext2_inode_t ji;
  uint32_t maxlen, first, seq, start, feat_incompat;
  uint32_t tag_bytes;
  uint32_t *rev_blk, *rev_seq; // bloques revocados y la transacción que los revoca
  uint32_t nrev, caprev;
  uint8_t *tmp;
} jrn_t;

static int jrn_pblk(jrn_t *j, uint32_t idx, uint32_t *out) {
  if (idx >= j->maxlen)
    return -EIO;
  int rc = ext2_bmap(j->fs, &j->ji, idx, out);
  if (rc == 0 && *out == 0)
    rc = -EIO;
  return rc;
}
static uint32_t jrn_next(const jrn_t *j, uint32_t idx) {
  idx++;
  return idx >= j->maxlen ? j->first + (idx - j->maxlen) : idx;
}
static const uint8_t *jrn_get(jrn_t *j, uint32_t idx, bc_buf_t **h) {
  uint32_t pb;
  if (jrn_pblk(j, idx, &pb) != 0)
    return NULL;
  *h = bc_get(j->fs->bdev, pb, j->fs->bs);
  return *h ? bc_data(*h) : NULL;
}

static int jrn_revoke_add(jrn_t *j, uint32_t blk, uint32_t seq) {
  for (uint32_t i = 0; i < j->nrev; i++)
    if (j->rev_blk[i] == blk) {
      if ((int32_t)(seq - j->rev_seq[i]) > 0)
        j->rev_seq[i] = seq;
      return 0;
    }
  if (j->nrev == j->caprev) {
    uint32_t nc = j->caprev ? j->caprev * 2 : 256;
    uint32_t *nb = kmalloc((size_t)nc * 4), *ns = kmalloc((size_t)nc * 4);
    if (!nb || !ns) {
      kfree(nb);
      kfree(ns);
      return -ENOMEM;
    }
    if (j->nrev) {
      memcpy(nb, j->rev_blk, (size_t)j->nrev * 4);
      memcpy(ns, j->rev_seq, (size_t)j->nrev * 4);
    }
    kfree(j->rev_blk);
    kfree(j->rev_seq);
    j->rev_blk = nb;
    j->rev_seq = ns;
    j->caprev = nc;
  }
  j->rev_blk[j->nrev] = blk;
  j->rev_seq[j->nrev++] = seq;
  return 0;
}

// Recorre el journal. pass 0: busca el final; 1: recoge revocaciones; 2: aplica.
static int jrn_pass(jrn_t *j, int pass, uint32_t *end_seq) {
  ext2_fs_t *fs = j->fs;
  uint32_t idx = j->start, seq = j->seq;
  int is64 = (fs->incompat & EXT4_FEATURE_INCOMPAT_64BIT) != 0;
  uint32_t steps = 0;
  for (;;) {
    if (++steps > j->maxlen * 2)
      return -EIO;
    if (pass != 0 && (int32_t)(seq - *end_seq) >= 0)
      break; // más allá de la última transacción confirmada
    bc_buf_t *h = NULL;
    const uint8_t *d = jrn_get(j, idx, &h);
    if (!d)
      return -EIO;
    if (be32(d) != JBD2_MAGIC || be32(d + 8) != seq) {
      bc_put(h);
      break;
    }
    uint32_t type = be32(d + 4);
    if (type == JBD2_COMMIT) {
      bc_put(h);
      seq++;
      idx = jrn_next(j, idx);
    } else if (type == JBD2_REVOKE) {
      if (pass == 1) {
        uint32_t used = be32(d + 12), esz = (j->feat_incompat & JBD2_INC_64BIT) ? 8 : 4;
        if (used > fs->bs)
          used = fs->bs;
        for (uint32_t o = 16; o + esz <= used; o += esz) {
          uint32_t b = (esz == 8) ? be32(d + o + 4) : be32(d + o);
          if (jrn_revoke_add(j, b, seq) != 0) {
            bc_put(h);
            return -ENOMEM;
          }
        }
      }
      bc_put(h);
      idx = jrn_next(j, idx);
    } else if (type == JBD2_DESC) {
      uint32_t tail = (j->feat_incompat & (JBD2_INC_CSUM_V2 | JBD2_INC_CSUM_V3)) ? 4 : 0;
      uint32_t p = 12;
      uint32_t didx = jrn_next(j, idx);
      int rc = 0;
      while (p + j->tag_bytes <= fs->bs - tail) {
        uint32_t blk = be32(d + p), flags;
        if (j->feat_incompat & JBD2_INC_CSUM_V3) {
          flags = be32(d + p + 4);
          if (is64) blk = blk; // la mitad alta se ignora (FS < 2^32 bloques)
        } else {
          flags = be16(d + p + 6);
        }
        if (pass == 2) {
          int revoked = 0;
          for (uint32_t r = 0; r < j->nrev; r++)
            if (j->rev_blk[r] == blk && (int32_t)(j->rev_seq[r] - seq) >= 0)
              revoked = 1;
          if (!revoked && !(flags & JBD2_TAG_DELETED)) {
            bc_buf_t *sh = NULL;
            const uint8_t *src = jrn_get(j, didx, &sh);
            if (!src) {
              rc = -EIO;
              break;
            }
            if (blk >= fs->blocks_count) {
              bc_put(sh);
              rc = -EIO;
              break;
            }
            memcpy(j->tmp, src, fs->bs);
            bc_put(sh);
            if (flags & JBD2_TAG_ESCAPE)
              put_be32(j->tmp, JBD2_MAGIC);
            bc_buf_t *dh = bc_get_new(fs->bdev, blk, fs->bs);
            if (!dh) {
              rc = -EIO;
              break;
            }
            memcpy(bc_data(dh), j->tmp, fs->bs);
            bc_mark_dirty(dh);
            bc_put(dh);
          }
        }
        didx = jrn_next(j, didx);
        p += j->tag_bytes;
        if (!(flags & JBD2_TAG_SAME_UUID))
          p += 16;
        if (flags & JBD2_TAG_LAST)
          break;
      }
      bc_put(h);
      if (rc != 0)
        return rc;
      idx = didx;
    } else {
      bc_put(h);
      break;
    }
  }
  if (pass == 0)
    *end_seq = seq;
  return 0;
}

// Reproduce el journal de `fs` (montado en solo lectura) y lo deja limpio:
// escribe los bloques de las transacciones confirmadas, pone s_start=0 en el
// journal y quita needs_recovery del superbloque. 0 o -errno.
static int ext2_journal_replay(ext2_fs_t *fs) {
  if (!(fs->compat & EXT2_FEATURE_COMPAT_HAS_JOURNAL) || fs->journal_ino == 0)
    return -ENODEV; // journal externo: no soportado
  jrn_t j;
  memset(&j, 0, sizeof(j));
  j.fs = fs;
  if (ext2_read_inode(fs, fs->journal_ino, &j.ji) != 0)
    return -EIO;
  bc_buf_t *sbh = NULL;
  j.maxlen = UINT32_MAX; // para que jrn_pblk(0) funcione antes de conocerlo
  const uint8_t *jsb = jrn_get(&j, 0, &sbh);
  if (!jsb)
    return -EIO;
  uint32_t type = be32(jsb + 4), bsz = be32(jsb + 12);
  if (be32(jsb) != JBD2_MAGIC || (type != JBD2_SB_V1 && type != JBD2_SB_V2) ||
      bsz != fs->bs) {
    bc_put(sbh);
    LOG_ERR("[EXT2] %s: superbloque del journal inválido", fs->bdev->name);
    return -EINVAL;
  }
  j.maxlen = be32(jsb + 16);
  j.first = be32(jsb + 20);
  j.seq = be32(jsb + 24);
  j.start = be32(jsb + 28);
  uint32_t feat_in = (type == JBD2_SB_V2) ? be32(jsb + 40) : 0;
  bc_put(sbh);
  if (feat_in & JBD2_INC_FAST_COMMIT) {
    LOG_ERR("[EXT2] %s: journal con fast commit no soportado", fs->bdev->name);
    return -EOPNOTSUPP;
  }
  if (feat_in & ~(JBD2_INC_REVOKE | JBD2_INC_64BIT | JBD2_INC_CSUM_V2 | JBD2_INC_CSUM_V3 | 4u)) {
    LOG_ERR("[EXT2] %s: features del journal no soportadas 0x%x", fs->bdev->name, feat_in);
    return -EOPNOTSUPP;
  }
  j.feat_incompat = feat_in;
  if (j.maxlen < 8 || j.first == 0 || j.first >= j.maxlen)
    return -EINVAL;
  uint32_t tb = (feat_in & JBD2_INC_CSUM_V3) ? 16u : 12u;
  if (!(feat_in & JBD2_INC_CSUM_V3)) {
    if (feat_in & JBD2_INC_CSUM_V2) tb += 2;
    if (!(feat_in & JBD2_INC_64BIT)) tb -= 4;
  }
  j.tag_bytes = tb;
  j.tmp = kmalloc(fs->bs);
  if (!j.tmp)
    return -ENOMEM;
  int rc = 0;
  uint32_t end_seq = j.seq;
  if (j.start != 0) {
    rc = jrn_pass(&j, 0, &end_seq);
    if (rc == 0) rc = jrn_pass(&j, 1, &end_seq);
    if (rc == 0) rc = jrn_pass(&j, 2, &end_seq);
    LOG_INFO("[EXT2] %s: journal reproducido (secuencias %u..%u, %u revocaciones) rc=%d",
             fs->bdev->name, j.seq, end_seq, j.nrev, rc);
  }
  kfree(j.rev_blk);
  kfree(j.rev_seq);
  kfree(j.tmp);
  if (rc != 0)
    return rc;
  // Lo reproducido, firme antes de vaciar el log.
  if (bc_sync_dev(fs->bdev) != 0)
    return -EIO;
  // Journal limpio: start=0 y secuencia siguiente.
  uint32_t pb;
  if (jrn_pblk(&j, 0, &pb) != 0)
    return -EIO;
  bc_buf_t *jb = bc_get(fs->bdev, pb, fs->bs);
  if (!jb)
    return -EIO;
  uint8_t *jd = bc_data(jb);
  put_be32(jd + 24, j.start ? end_seq + 1 : j.seq);
  put_be32(jd + 28, 0);
  if (feat_in & (JBD2_INC_CSUM_V2 | JBD2_INC_CSUM_V3)) {
    put_be32(jd + 0xFC, 0);
    put_be32(jd + 0xFC, ext4_crc32c(~0u, jd, 1024));
  }
  bc_mark_dirty(jb);
  bc_put(jb);
  // Superbloque del FS: quitar needs_recovery (y recalcular su checksum).
  uint32_t sblk = 1024 / fs->bs, soff = 1024 % fs->bs;
  bc_buf_t *sb = bc_get(fs->bdev, sblk, fs->bs);
  if (!sb)
    return -EIO;
  uint8_t *sd = (uint8_t *)bc_data(sb) + soff;
  uint32_t inc;
  memcpy(&inc, sd + 96, 4);
  inc &= ~EXT2_FEATURE_INCOMPAT_RECOVER;
  memcpy(sd + 96, &inc, 4);
  if (fs->ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) {
    uint32_t c = ext4_crc32c(~0u, sd, 1020);
    memcpy(sd + 1020, &c, 4);
  }
  bc_mark_dirty(sb);
  bc_put(sb);
  return bc_sync_dev(fs->bdev) == 0 ? 0 : -EIO;
}

// ---------------------------------------------------------------------------
// E9 (L4): escritura por el journal. Cada volcado de metadatos es una
// transacción jbd2 completa (descriptores + bloques + commit) que se añade al
// final del log; a su sitio van más tarde y juntos (bcache, lista `home`). Son dos
// vaciados de la caché del disco por transacción. El log se vacía (start = 0, con
// los bloques ya firmes en su sitio) cuando queda poco sitio, en sync(2), al
// desmontar y antes de reutilizar bloques liberados que esten en el log (`logged`):
// así no hacen falta registros de revocación. Si se
// va la luz, el siguiente montaje reproduce las transacciones confirmadas.
// ---------------------------------------------------------------------------
#define JNL_STAGE 128u // bloques por escritura
typedef struct ext2_jnl {
  ext2_fs_t *fs;
  uint32_t *map;
  uint32_t head, used; // siguiente bloque libre del log y cuantos hay ocupados
  uint8_t *stage;      // bloques seguidos aun sin mandar al disco
  uint32_t sblk, sn;
  uint32_t maxlen, first, seq, tag_bytes, cap, seed;
  int v3;
  uint8_t uuid[16];
  uint8_t *jsb, *desc;
  // Bloques con copia en el log desde que se vacio: tabla abierta, 0 = libre.
  // logpos: donde esta su ultima copia confirmada (bit 31: empezaba por el numero
  // magico del journal, que en el log va a cero).
  uint32_t *logged, *logpos, logmask, nlogged;
} ext2_jnl_t;

static uint32_t ext2_jnl_cap(const ext2_fs_t *fs) { return fs->jn->cap; }
static uint32_t ext2_jnl_room(const ext2_fs_t *fs) { return fs->jn->maxlen - fs->jn->first; }

static void put_be16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v >> 8);
  p[1] = (uint8_t)v;
}

// Lee y valida el superbloque del journal. 0 si lo sabemos escribir.
static int jnl_read_sb(ext2_fs_t *fs, jrn_t *j, uint32_t *feat, uint8_t *uuid) {
  if (!(fs->compat & EXT2_FEATURE_COMPAT_HAS_JOURNAL) || fs->journal_ino == 0)
    return -ENODEV;
  memset(j, 0, sizeof(*j));
  j->fs = fs;
  if (ext2_read_inode(fs, fs->journal_ino, &j->ji) != 0)
    return -EIO;
  j->maxlen = UINT32_MAX;
  bc_buf_t *h = NULL;
  const uint8_t *sb = jrn_get(j, 0, &h);
  if (!sb)
    return -EIO;
  uint32_t type = be32(sb + 4);
  int ok = be32(sb) == JBD2_MAGIC && type == JBD2_SB_V2 && be32(sb + 12) == fs->bs;
  if (ok) {
    j->maxlen = be32(sb + 16);
    j->first = be32(sb + 20);
    j->seq = be32(sb + 24);
    j->start = be32(sb + 28);
    *feat = be32(sb + 40);
    if (uuid)
      memcpy(uuid, sb + 0x30, 16);
  }
  bc_put(h);
  if (!ok || j->maxlen < 64 || j->first == 0 || j->first >= j->maxlen)
    return -EINVAL;
  // Soportado: revoke, 64bit y csum v3 (el v2, async commit y fast commit no).
  if (*feat & ~(JBD2_INC_REVOKE | JBD2_INC_64BIT | JBD2_INC_CSUM_V3))
    return -EOPNOTSUPP;
  return 0;
}

static int ext2_jnl_probe_fs(ext2_fs_t *fs) {
  jrn_t j;
  uint32_t feat = 0;
  return jnl_read_sb(fs, &j, &feat, NULL) == 0;
}

static int jnl_wr(ext2_jnl_t *j, uint32_t idx, const void *buf) {
  ext2_fs_t *fs = j->fs;
  uint32_t ss = fs->bdev->sector_size;
  return bdev_write(fs->bdev, (uint64_t)j->map[idx] * (fs->bs / ss), fs->bs / ss, buf);
}
static uint32_t jnl_next(const ext2_jnl_t *j, uint32_t idx) {
  idx++;
  return idx >= j->maxlen ? j->first : idx;
}

static int jnl_write_sb(ext2_jnl_t *j, uint32_t start, uint32_t seq) {
  put_be32(j->jsb + 24, seq);
  put_be32(j->jsb + 28, start);
  if (j->v3) {
    put_be32(j->jsb + 0xFC, 0);
    put_be32(j->jsb + 0xFC, ext4_crc32c(~0u, j->jsb, 1024));
  }
  return jnl_wr(j, 0, j->jsb);
}

static int jnl_unstage(ext2_jnl_t *j) {
  ext2_fs_t *fs = j->fs;
  uint32_t spb = fs->bs / fs->bdev->sector_size, n = j->sn;
  j->sn = 0;
  return n ? bdev_write(fs->bdev, (uint64_t)j->sblk * spb, n * spb, j->stage) : 0;
}

// Añade un bloque al log. Devuelve su copia (valida hasta el siguiente) o NULL.
static uint8_t *jnl_add(ext2_jnl_t *j, uint32_t *idx, const void *data) {
  uint32_t pb = j->map[*idx];
  if (j->sn && (j->sn == JNL_STAGE || pb != j->sblk + j->sn) && jnl_unstage(j) != 0)
    return NULL;
  if (!j->sn)
    j->sblk = pb;
  uint8_t *p = j->stage + (size_t)j->sn++ * j->fs->bs;
  memcpy(p, data, j->fs->bs);
  *idx = jnl_next(j, *idx);
  return p;
}

// Entrada de `blk` en la tabla, o la libre donde iria.
static uint32_t jnl_slot(const ext2_jnl_t *j, uint32_t blk) {
  uint32_t i = blk * 2654435761u & j->logmask;
  while (j->logged[i] && j->logged[i] != blk)
    i = (i + 1) & j->logmask;
  return i;
}
#define JNL_NOTE_FULL(j) ((j)->nlogged > (j)->logmask / 4 * 3)
static void jnl_note(ext2_jnl_t *j, uint32_t blk) {
  if (JNL_NOTE_FULL(j)) // solo tras muchos errores: jnl_has dira que si a todo
    return;
  uint32_t i = jnl_slot(j, blk);
  if (!j->logged[i]) {
    __atomic_store_n(&j->logged[i], blk, __ATOMIC_RELEASE);
    j->nlogged++;
  }
}
// Alguno de [blk, blk+n) tiene copia en el log: reproducirlo lo pisaria.
static int jnl_has(const ext2_jnl_t *j, uint32_t blk, uint32_t n) {
  if (!j->used)
    return 0;
  if (JNL_NOTE_FULL(j))
    return 1;
  if (n > j->logmask) {
    for (uint32_t i = 0; i <= j->logmask; i++)
      if (j->logged[i] && j->logged[i] - blk < n)
        return 1;
    return 0;
  }
  for (uint32_t k = 0; k < n; k++)
    for (uint32_t i = (blk + k) * 2654435761u & j->logmask; j->logged[i];
         i = (i + 1) & j->logmask)
      if (j->logged[i] == blk + k)
        return 1;
  return 0;
}
// Los `nb` primeros tramos liberados se pueden volver a dar sin vaciar el log.
// Con fs->lock, y ya volcado lo que los solto.
static int ext2_frees_logged(ext2_fs_t *fs, uint32_t nb) {
  for (uint32_t i = 0; fs->jn && i < nb; i++)
    if (jnl_has(fs->jn, fs->pend_blk[i].pblk, fs->pend_blk[i].run & ~EXT2_RUN_BUSY))
      return 1;
  return 0;
}

// Escribe `n` bloques de metadatos como una transacción y la confirma. 1 = hecho,
// pero queda poco log: lo confirmado debe ir ya a su sitio.
static int jnl_commit(void *priv, bc_buf_t **bufs, uint32_t n) {
  ext2_jnl_t *j = priv;
  ext2_fs_t *fs = j->fs;
  uint32_t bs = fs->bs, tb = j->tag_bytes, tail = j->v3 ? 4 : 0;
  uint32_t per = (bs - 12 - tail - 16) / tb;
  uint32_t need = n + (n + per - 1) / per + 1;
  if (need > j->maxlen - j->first) { // ni a medias ni repartida: no se confirma
    LOG_ERR("[EXT2] %s: %u bloques de metadatos no caben en el journal",
            fs->bdev->name, n);
    return -EFBIG;
  }
  if (j->used + need > j->maxlen - j->first)
    return -ENOSPC;
  uint32_t seq = j->seq, idx = j->head, i = 0;
  // Antes de escribir: nunca hay menos bloques apuntados que copias en el log.
  for (uint32_t k = 0; k < n; k++)
    jnl_note(j, (uint32_t)bc_block_no(bufs[k]));
  uint8_t seqb[4];
  put_be32(seqb, seq);
  j->sn = 0;
  // Log vacio: el superbloque del journal pasa a apuntar aqui. Hasta que llegue el
  // commit no hay nada que reproducir.
  if (!j->used && jnl_write_sb(j, j->head, seq) != 0)
    return -EIO;
  while (i < n) {
    uint32_t cnt = n - i < per ? n - i : per;
    uint8_t *d = j->desc;
    memset(d, 0, bs);
    put_be32(d, JBD2_MAGIC);
    put_be32(d + 4, JBD2_DESC);
    put_be32(d + 8, seq);
    uint32_t p = 12;
    for (uint32_t k = 0; k < cnt; k++) {
      const uint8_t *src = bc_data(bufs[i + k]);
      uint32_t flags = (k ? JBD2_TAG_SAME_UUID : 0) |
                       (k == cnt - 1 ? JBD2_TAG_LAST : 0);
      int esc = be32(src) == JBD2_MAGIC;
      if (esc)
        flags |= JBD2_TAG_ESCAPE;
      put_be32(d + p, (uint32_t)bc_block_no(bufs[i + k]));
      if (j->v3) {
        static const uint8_t zero[4];
        uint32_t c = ext4_crc32c(j->seed, seqb, 4);
        c = ext4_crc32c(c, esc ? zero : src, 4);
        c = ext4_crc32c(c, src + 4, bs - 4);
        put_be32(d + p + 4, flags);
        put_be32(d + p + 12, c);
      } else {
        put_be16(d + p + 6, (uint16_t)flags);
      }
      p += tb;
      if (k == 0) {
        memcpy(d + p, j->uuid, 16);
        p += 16;
      }
    }
    if (j->v3)
      put_be32(d + bs - 4, ext4_crc32c(j->seed, d, bs));
    if (!jnl_add(j, &idx, d))
      return -EIO;
    for (uint32_t k = 0; k < cnt; k++, i++) {
      uint8_t *c = jnl_add(j, &idx, bc_data(bufs[i]));
      if (!c)
        return -EIO;
      if (be32(c) == JBD2_MAGIC)
        memset(c, 0, 4);
    }
  }
  // Datos de ficheros, descriptores y bloques antes que el commit.
  if (jnl_unstage(j) != 0 || bdev_flush(fs->bdev) != 0)
    return -EIO;
  uint8_t *cb = j->desc;
  memset(cb, 0, bs);
  put_be32(cb, JBD2_MAGIC);
  put_be32(cb + 4, JBD2_COMMIT);
  put_be32(cb + 8, seq);
  uint64_t now = rtc_get_epoch();
  put_be32(cb + 48, (uint32_t)(now >> 32));
  put_be32(cb + 52, (uint32_t)now);
  if (j->v3)
    put_be32(cb + 16, ext4_crc32c(j->seed, cb, bs));
  if (jnl_wr(j, idx, cb) != 0 || bdev_flush(fs->bdev) != 0)
    return -EIO;
  // Confirmada: desde ahora la copia buena de cada bloque es esta.
  idx = j->head;
  for (i = 0; i < n; i++) {
    if (i % per == 0)
      idx = jnl_next(j, idx); // descriptor
    uint32_t s = jnl_slot(j, (uint32_t)bc_block_no(bufs[i]));
    if (j->logged[s])
      j->logpos[s] = idx | (be32(bc_data(bufs[i])) == JBD2_MAGIC ? 1u << 31 : 0);
    idx = jnl_next(j, idx);
  }
  j->head = jnl_next(j, idx);
  j->used += need;
  j->seq++;
  uint32_t room = j->maxlen - j->first;
  uint32_t room2 = room - j->used;
  if (room < 4 * j->cap || room2 < 2 * j->cap + 64)
    return 2;
  return room2 < room / 2;
}

// Lee del log la ultima copia confirmada de `blk`.
static int jnl_old(void *priv, uint32_t blk, void *buf) {
  ext2_jnl_t *j = priv;
  ext2_fs_t *fs = j->fs;
  uint32_t s = jnl_slot(j, blk), spb = fs->bs / fs->bdev->sector_size;
  uint32_t pos = j->logged[s] ? j->logpos[s] : 0;
  if (!pos || bdev_read(fs->bdev, (uint64_t)j->map[pos & ~(1u << 31)] * spb, spb, buf) != 0)
    return -EIO;
  if (pos >> 31)
    put_be32(buf, JBD2_MAGIC);
  return 0;
}

// Vacia el log: lo confirmado ya esta escrito en su sitio.
static int jnl_ckpt(void *priv) {
  ext2_jnl_t *j = priv;
  block_device_t *bdev = j->fs->bdev;
  if (!j->used)
    return 0;
  if (bdev_flush(bdev) != 0 || jnl_write_sb(j, 0, j->seq) != 0 ||
      bdev_flush(bdev) != 0)
    return -EIO;
  j->used = 0;
  j->head = j->first;
  memset(j->logged, 0, ((size_t)j->logmask + 1) * 4);
  memset(j->logpos, 0, ((size_t)j->logmask + 1) * 4);
  j->nlogged = 0;
  return 0;
}

static int ext2_jnl_open(ext2_fs_t *fs) {
  if (fs->jn)
    return 0;
  jrn_t jr;
  uint32_t feat = 0;
  ext2_jnl_t *j = kmalloc(sizeof(*j));
  if (!j)
    return -ENOMEM;
  memset(j, 0, sizeof(*j));
  int rc = jnl_read_sb(fs, &jr, &feat, j->uuid);
  if (rc != 0 || jr.start != 0) {
    kfree(j);
    return rc ? rc : -EBUSY; // con start != 0 hay que reproducirlo antes
  }
  j->fs = fs;
  j->maxlen = jr.maxlen;
  j->first = jr.first;
  j->seq = jr.seq;
  j->v3 = (feat & JBD2_INC_CSUM_V3) != 0;
  j->tag_bytes = j->v3 ? 16u : ((feat & JBD2_INC_64BIT) ? 12u : 8u);
  j->seed = ext4_crc32c(~0u, j->uuid, 16);
  j->map = kmalloc((size_t)j->maxlen * 4);
  j->jsb = kmalloc(fs->bs);
  j->desc = kmalloc(fs->bs);
  j->stage = kmalloc_dirty((size_t)JNL_STAGE * fs->bs);
  j->logmask = 1024;
  while (j->logmask < j->maxlen * 2 && j->logmask < 1u << 30)
    j->logmask *= 2;
  j->logged = kzalloc((size_t)j->logmask * 4);
  j->logpos = kzalloc((size_t)j->logmask * 4);
  j->logmask--;
  if (!j->map || !j->jsb || !j->desc || !j->stage || !j->logged || !j->logpos) {
    rc = -ENOMEM;
    goto fail;
  }
  for (uint32_t k = 0; k < j->maxlen; k++) {
    uint32_t pb;
    if (jrn_pblk(&jr, k, &pb) != 0) {
      rc = -EIO;
      goto fail;
    }
    j->map[k] = pb;
  }
  {
    bc_buf_t *h = bc_get(fs->bdev, j->map[0], fs->bs);
    if (!h) {
      rc = -EIO;
      goto fail;
    }
    memcpy(j->jsb, bc_data(h), fs->bs);
    bc_put(h);
  }
  // cap: tamaño que se busca por transacción; el tope de verdad es el log entero.
  uint32_t room = j->maxlen - j->first - 2;
  uint32_t per_desc = (fs->bs - 12 - (j->v3 ? 4 : 0) - 16) / j->tag_bytes;
  if (per_desc == 0) {
    rc = -EINVAL;
    goto fail;
  }
  j->cap = (uint32_t)((uint64_t)room * per_desc / (per_desc + 1));
  if (j->cap > room / 5 && room / 5 >= 256)
    j->cap = room / 5; // sitio para ir dejando transacciones (ver jnl_commit)
  else if (j->cap > room / 2 && room / 2 >= 256)
    j->cap = room / 2; // que quepan al menos dos
  if (j->cap > 2048)
    j->cap = 2048;
  if (j->cap < 8) {
    rc = -EINVAL;
    goto fail;
  }
  fs->jn = j;
  j->head = j->first;
  bc_set_journal(fs->bdev, jnl_commit, jnl_ckpt, jnl_old, j);
  LOG_INFO("[EXT2] %s: escrituras por el journal (%u bloques, transacciones de hasta %u)",
           fs->bdev->name, j->maxlen, j->cap);
  return 0;
fail:
  kfree(j->map);
  kfree(j->jsb);
  kfree(j->desc);
  kfree(j->stage);
  kfree(j->logged);
  kfree(j->logpos);
  kfree(j);
  return rc;
}

static void ext2_jnl_close(ext2_fs_t *fs) {
  ext2_jnl_t *j = fs->jn;
  if (!j)
    return;
  bc_set_journal(fs->bdev, NULL, NULL, NULL, NULL);
  fs->jn = NULL;
  kfree(j->map);
  kfree(j->jsb);
  kfree(j->desc);
  kfree(j->stage);
  kfree(j->logged);
  kfree(j->logpos);
  kfree(j);
}

int ext2_mount_bdev_rw(const char *bdev_name, const char *mount_path, int rw) {
  if (!bdev_name || !mount_path)
    return -EINVAL;
  block_device_t *bdev = blk_lookup(bdev_name);
  if (!bdev)
    return -ENOENT;
  void *priv = NULL;
  vfs_register_iterate(&ext2_node_ops, ext2_iterate);
  vfs_register_lookup_ex(&ext2_fs_ops, ext2_lookup_ex);
  int rc = ext2_mount(bdev, &priv);
  if (rc != 0)
    return rc;
  if (rw && (((ext2_fs_t *)priv)->incompat & EXT2_FEATURE_INCOMPAT_RECOVER)) {
    // E9.1: reproducir el journal y volver a montar con el estado ya al día.
    int jrc = ext2_journal_replay(priv);
    ext2_umount(priv);
    priv = NULL;
    if (jrc != 0)
      return jrc;
    rc = ext2_mount(bdev, &priv);
    if (rc != 0)
      return rc;
  }
  if (rw) {
    rc = ext2_remount(priv, 1);
    if (rc != 0) {
      ext2_umount(priv);
      return rc;
    }
  }
  rc = vfs_mount(mount_path, &ext2_fs_ops, priv);
  if (rc != 0) {
    ext2_umount(priv);
    return rc;
  }
  if (!rw)
    vfs_set_mount_flags(mount_path, VFS_MS_RDONLY);
  return 0;
}

int ext2_mount_bdev(const char *bdev_name, const char *mount_path) {
  return ext2_mount_bdev_rw(bdev_name, mount_path, 0);
}
