// kernel/fuse.h — FUSE: sistemas de ficheros atendidos por un proceso de
// usuario a traves de /dev/fuse (protocolo de Linux 7.x). Lo usan libfuse3 y
// fusermount3: revokefs-fuse (Flatpak), AppImage, sshfs...
#ifndef KERNEL_FUSE_H
#define KERNEL_FUSE_H

#include <stdbool.h>
#include "vfs.h"

// Ops de /dev/fuse (devfs, 10:229).
extern vfs_ops_t fuse_dev_ops;
struct vfs_fs_ops *fuse_get_vfs_ops(void);

// Una respuesta completa (writev junta los trozos antes).
int64_t fuse_dev_reply(vfs_node_t *dev, const void *msg, size_t n);
// close() de un fichero FUSE: FUSE_FLUSH y su error.
int fuse_flush_node(vfs_node_t *node);
// Referencia a la conexion mientras dura un lookup/statfs: el demonio puede
// tardar y el montaje desaparecer entretanto.
void fuse_pin(void *priv);
void fuse_unpin(void *priv);

// mount(2) con tipo "fuse": `data` es "fd=N,rootmode=M,user_id=U,group_id=G
// [,allow_other][,default_permissions]" y `dev` el nodo abierto como N.
// 0 y la instancia en *out, o -errno.
int fuse_new(vfs_node_t *dev, const char *type, const char *source,
             const char *data, void **out);
// El montaje no llego a hacerse.
void fuse_discard(void *priv);

// Tipo, origen y opciones de un montaje, para /proc/mounts. No duerme.
void fuse_describe(void *priv, struct vfs_mount_desc *d);

// Trae del demonio tamano y metadatos de un nodo abierto (fstat, SEEK_END).
void fuse_refresh_node(vfs_node_t *node);

#endif
