// kernel/procfs_dyn.h — entradas de /proc creadas en marcha (drivers LinuxKPI).
//
// Mismo registro que sysfs_dyn (rutas, atributos con callbacks y enlaces), en
// una instancia aparte cuyas rutas cuelgan de /proc: "asound/cards".
#ifndef KERNEL_PROCFS_DYN_H
#define KERNEL_PROCFS_DYN_H

#include "sysfs_dyn.h"

// Lo que puede devolver show: el volcado de un codec HDA pasa de 4 KiB.
#define PROCFS_DYN_ATTR_BUF (128 * 1024)

int procfs_dyn_add_symlink(const char *path, const char *target);
int procfs_dyn_add_attr(const char *path, const sysfs_dyn_attr_ops_t *ops,
                        void *ctx, uint32_t mode);
int procfs_dyn_remove_tree(const char *prefix);
int procfs_dyn_get(const char *path, char **data, size_t *len);
int procfs_dyn_readdir(const char *dir, uint64_t index, vfs_dirent_t *out);

#endif
