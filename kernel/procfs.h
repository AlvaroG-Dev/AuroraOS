// kernel/procfs.h
#ifndef KERNEL_PROCFS_H
#define KERNEL_PROCFS_H

// [3.3] procfs: sistema de ficheros virtual con contenido generado
// on-demand. Sin estado persistente, sin inodos, sin fds dedicados.
//
// El contenido se genera en cada lookup, así que cada open/read ve
// valores frescos (uptime, meminfo). El nodo lleva un buffer priv
// con el contenido y node->size = strlen(buffer). ops->read copia
// del buffer; ops->close libera el buffer.

#include <stddef.h>

struct vfs_fs_ops;

// Devuelve las vfs_fs_ops de procfs para pasarlas a vfs_mount().
struct vfs_fs_ops *procfs_get_vfs_ops(void);

// <pid>/root/... (ruta relativa al montaje de procfs) de un proceso que vive en
// otro espacio de montaje o en un chroot: como el enlace magico de Linux, se
// resuelve en SU vista. Devuelve 1 y deja en ns una referencia a su espacio
// (NULL = el inicial), en root su chroot ("" si no hay), en plen lo que ocupa
// "<pid>/root" dentro de rel. 0 = tratarlo como un enlace normal.
int procfs_task_root(const char *rel, void **ns, char *root, size_t rn,
                     size_t *plen);

#endif