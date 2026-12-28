/* SPDX-License-Identifier: GPL-2.0-only */
/* /proc para drivers (N2): Aurora no tiene procfs del lado kernel. Las entradas
 * "se crean" (puntero ficticio no NULL) pero nadie las ve: el driver de NVIDIA
 * trata NULL como ENOMEM y no carga. */
#ifndef _LKPI_LINUX_PROC_FS_H
#define _LKPI_LINUX_PROC_FS_H
#include <linux/types.h>
#include <linux/fs.h>
#include <linux/stat.h>
#include <linux/seq_file.h>
#include <linux/cdev.h>

#ifdef LKPI_REAL_PROC
/* Con -DLKPI_REAL_PROC (lkpi_snd) las entradas existen de verdad en /proc
 * (kernel/linuxkpi/fs/proc.c). Solo lectura y solo ficheros seq_file. */
struct proc_dir_entry;
struct proc_ops {
	unsigned int proc_flags;
	int (*proc_open)(struct inode *, struct file *);
	ssize_t (*proc_read)(struct file *, char __user *, size_t, loff_t *);
	ssize_t (*proc_write)(struct file *, const char __user *, size_t, loff_t *);
	loff_t (*proc_lseek)(struct file *, loff_t, int);
	int (*proc_release)(struct inode *, struct file *);
	__poll_t (*proc_poll)(struct file *, struct poll_table_struct *);
	long (*proc_ioctl)(struct file *, unsigned int, unsigned long);
	int (*proc_mmap)(struct file *, struct vm_area_struct *);
};
struct proc_dir_entry *lkpi_proc_mkdir(const char *n, struct proc_dir_entry *parent);
struct proc_dir_entry *lkpi_proc_create_data(const char *n, umode_t m, struct proc_dir_entry *parent,
					     const struct proc_ops *ops, void *data);
struct proc_dir_entry *lkpi_proc_symlink(const char *n, struct proc_dir_entry *parent, const char *dest);
void lkpi_proc_set_size(struct proc_dir_entry *p, loff_t size);
void lkpi_proc_remove(struct proc_dir_entry *p);
void *lkpi_pde_data(const struct inode *i);
#define proc_mkdir(n, p)		lkpi_proc_mkdir(n, p)
#define proc_mkdir_mode(n, m, p)	lkpi_proc_mkdir(n, p)
#define proc_create_data(n, m, p, o, d)	lkpi_proc_create_data(n, m, p, o, d)
#define proc_create(n, m, p, o)		lkpi_proc_create_data(n, m, p, o, NULL)
#define proc_symlink(n, p, d)		lkpi_proc_symlink(n, p, d)
#define proc_set_size(p, s)		lkpi_proc_set_size(p, s)
#define proc_remove(p)			lkpi_proc_remove(p)
#define pde_data(i)			lkpi_pde_data(i)
#else
struct proc_dir_entry { int __lkpi_dummy; };
static inline struct proc_dir_entry *__lkpi_pde(void) { static struct proc_dir_entry pde; return &pde; }
static inline struct proc_dir_entry *proc_mkdir_mode(const char *n, umode_t m, struct proc_dir_entry *p) { return __lkpi_pde(); }
static inline struct proc_dir_entry *proc_mkdir(const char *n, struct proc_dir_entry *p) { return __lkpi_pde(); }
static inline struct proc_dir_entry *proc_create_data(const char *n, umode_t m, struct proc_dir_entry *p,
						      const struct file_operations *f, void *d) { return __lkpi_pde(); }
static inline struct proc_dir_entry *proc_create(const char *n, umode_t m, struct proc_dir_entry *p,
						 const struct file_operations *f) { return __lkpi_pde(); }
static inline void remove_proc_entry(const char *n, struct proc_dir_entry *p) {}
static inline void proc_remove(struct proc_dir_entry *p) {}
static inline void *pde_data(const struct inode *i) { return NULL; }
#endif /* LKPI_REAL_PROC */
#define PDE_DATA(i) pde_data(i)
#endif
