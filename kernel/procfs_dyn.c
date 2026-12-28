// kernel/procfs_dyn.c — segunda instancia del registro de sysfs_dyn.c, para
// /proc. Ver procfs_dyn.h.
#define SYSFS_DYN_ATTR_BUF (128 * 1024)
#define sysfs_dyn_set_file procfs_dyn_set_file
#define sysfs_dyn_add_symlink procfs_dyn_add_symlink
#define sysfs_dyn_add_attr procfs_dyn_add_attr
#define sysfs_dyn_remove procfs_dyn_remove
#define sysfs_dyn_remove_tree procfs_dyn_remove_tree
#define sysfs_dyn_get procfs_dyn_get
#define sysfs_dyn_mode procfs_dyn_mode
#define sysfs_dyn_store procfs_dyn_store
#define sysfs_dyn_readdir procfs_dyn_readdir
#include "sysfs_dyn.c"
