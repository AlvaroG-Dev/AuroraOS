// SPDX-License-Identifier: GPL-2.0-only
/* /proc para drivers de Linux (LKPI_REAL_PROC, ver linux/proc_fs.h) sobre
 * kernel/procfs_dyn.c. Cada lectura abre el fichero, genera toda la salida de
 * su seq_file y lo cierra. */
#define LKPI_REAL_PROC 1
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>

typedef struct {
	long (*show)(void *ctx, char *buf, size_t size);
	long (*store)(void *ctx, const char *buf, size_t len);
} kproc_ops_t;
extern int procfs_dyn_add_attr(const char *path, const kproc_ops_t *ops, void *ctx, u32 mode);
extern int procfs_dyn_add_symlink(const char *path, const char *target);
extern int procfs_dyn_remove_tree(const char *prefix);

#define PROC_PATH 96
struct proc_dir_entry {
	struct list_head list;
	const struct proc_ops *ops;
	void *data;
	char path[PROC_PATH];
};

static LIST_HEAD(proc_entries);
static DEFINE_MUTEX(proc_lock);

static struct proc_dir_entry *pde_new(const char *name, struct proc_dir_entry *parent)
{
	struct proc_dir_entry *p = kzalloc(sizeof(*p), GFP_KERNEL);

	if (!p)
		return NULL;
	if (snprintf(p->path, sizeof(p->path), "%s%s%s", parent ? parent->path : "",
		     parent ? "/" : "", name) >= (int)sizeof(p->path)) {
		kfree(p);
		return NULL;
	}
	return p;
}

static struct proc_dir_entry *pde_add(struct proc_dir_entry *p, int err)
{
	if (err) {
		kfree(p);
		return NULL;
	}
	mutex_lock(&proc_lock);
	list_add_tail(&p->list, &proc_entries);
	mutex_unlock(&proc_lock);
	return p;
}

static long proc_show(void *ctx, char *buf, size_t size)
{
	struct proc_dir_entry *p = ctx;
	struct inode *inode;
	struct file *file;
	long n;

	if (p->ops->proc_read != seq_read)
		return -EIO;
	inode = kzalloc(sizeof(*inode), GFP_KERNEL);
	file = kzalloc(sizeof(*file), GFP_KERNEL);
	if (!inode || !file) {
		n = -ENOMEM;
		goto out;
	}
	inode->i_private = p;
	file->f_inode = inode;
	file->f_mode = FMODE_READ;
	n = p->ops->proc_open(inode, file);
	if (n < 0)
		goto out;
	n = lkpi_seq_snapshot(file, buf, size);
	p->ops->proc_release(inode, file);
out:
	kfree(file);
	kfree(inode);
	return n;
}

static const kproc_ops_t proc_file_ops = { .show = proc_show };

struct proc_dir_entry *lkpi_proc_mkdir(const char *n, struct proc_dir_entry *parent)
{
	struct proc_dir_entry *p = pde_new(n, parent);

	/* Los directorios son implicitos: aparecen con su primer fichero. */
	return p ? pde_add(p, 0) : NULL;
}
EXPORT_SYMBOL(lkpi_proc_mkdir);

struct proc_dir_entry *lkpi_proc_create_data(const char *n, umode_t m, struct proc_dir_entry *parent,
					     const struct proc_ops *ops, void *data)
{
	struct proc_dir_entry *p = pde_new(n, parent);

	if (!p)
		return NULL;
	p->ops = ops;
	p->data = data;
	return pde_add(p, procfs_dyn_add_attr(p->path, &proc_file_ops, p, m & 0444));
}
EXPORT_SYMBOL(lkpi_proc_create_data);

struct proc_dir_entry *lkpi_proc_symlink(const char *n, struct proc_dir_entry *parent, const char *dest)
{
	struct proc_dir_entry *p = pde_new(n, parent);
	char target[PROC_PATH + 16];

	if (!p)
		return NULL;
	if (dest[0] == '/')
		snprintf(target, sizeof(target), "%s", dest);
	else
		snprintf(target, sizeof(target), "/proc/%s%s%s", parent ? parent->path : "",
			 parent ? "/" : "", dest);
	return pde_add(p, procfs_dyn_add_symlink(p->path, target));
}
EXPORT_SYMBOL(lkpi_proc_symlink);

void lkpi_proc_set_size(struct proc_dir_entry *p, loff_t size)
{
}
EXPORT_SYMBOL(lkpi_proc_set_size);

/* Quita la entrada y todo lo que cuelga de ella; espera a las lecturas en curso. */
void lkpi_proc_remove(struct proc_dir_entry *p)
{
	struct proc_dir_entry *q, *tmp;
	LIST_HEAD(dead);
	size_t l;

	if (!p)
		return;
	procfs_dyn_remove_tree(p->path);
	l = strlen(p->path);
	mutex_lock(&proc_lock);
	list_for_each_entry_safe(q, tmp, &proc_entries, list)
		if (q == p || (!strncmp(q->path, p->path, l) && q->path[l] == '/'))
			list_move(&q->list, &dead);
	mutex_unlock(&proc_lock);
	list_for_each_entry_safe(q, tmp, &dead, list)
		kfree(q);
}
EXPORT_SYMBOL(lkpi_proc_remove);

void *lkpi_pde_data(const struct inode *i)
{
	return ((struct proc_dir_entry *)i->i_private)->data;
}
EXPORT_SYMBOL(lkpi_pde_data);
