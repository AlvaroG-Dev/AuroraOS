/* SPDX-License-Identifier: GPL-2.0-only */
/* Cabecera que se incluye (-include) en todo lo que compila sound/ de Linux sobre LinuxKPI:
 * lo que las cabeceras reales de ALSA esperan de <linux/...> y la capa aun no trae. */
#ifndef _LKPI_SND_PRELUDE_H
#define _LKPI_SND_PRELUDE_H
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/atomic.h>
#include <linux/workqueue.h>
#include <linux/timer.h>
#include <linux/time.h>
#include <linux/stat.h>
#include <linux/uio.h>
#include <linux/fs.h>
#include <linux/hrtimer.h>
#include <linux/dma-mapping.h>
#include <linux/errno.h>

/* Tipos de la UAPI que asound.h espera (en Linux los trae uapi/linux/time.h y posix_types.h). */
#ifndef __kernel_off_t
typedef __kernel_long_t __lkpi_snd_off_t;
#define __kernel_off_t __lkpi_snd_off_t
#endif
#ifndef __kernel_pid_t
#define __kernel_pid_t int
#endif
struct timespec {
	long tv_sec;
	long tv_nsec;
};
struct __kernel_timespec {
	long long tv_sec;
	long long tv_nsec;
};
#define MODULE_ALIAS_CHARDEV(major, minor)

/* Los modulos de sonido se cargan todos a la vez (lkpi.load / autocarga): sin demand-loading. */
#ifndef request_module
#define request_module(...) (0)
#endif

#ifndef atomic_inc_unless_negative
static inline bool atomic_inc_unless_negative(atomic_t *v)
{
	int c = atomic_read(v);

	do {
		if (c < 0)
			return false;
	} while (!atomic_try_cmpxchg(v, &c, c + 1));
	return true;
}
#endif
#ifndef atomic_dec_unless_positive
static inline bool atomic_dec_unless_positive(atomic_t *v)
{
	int c = atomic_read(v);

	do {
		if (c > 0)
			return false;
	} while (!atomic_try_cmpxchg(v, &c, c - 1));
	return true;
}
#endif

/* Buffers dispersos de dma-mapping: no hay (memalloc.c se parchea para no usarlos). */
struct sg_table;
struct vm_area_struct;
static inline struct sg_table *dma_alloc_noncontiguous(struct device *dev, size_t size,
						       enum dma_data_direction dir, gfp_t gfp,
						       unsigned long attrs) { return NULL; }
static inline void dma_free_noncontiguous(struct device *dev, size_t size, struct sg_table *sgt,
					  enum dma_data_direction dir) {}
static inline void *dma_vmap_noncontiguous(struct device *dev, size_t size, struct sg_table *sgt)
{ return NULL; }
static inline void dma_vunmap_noncontiguous(struct device *dev, void *vaddr) {}
static inline int dma_mmap_noncontiguous(struct device *dev, struct vm_area_struct *vma,
					 size_t size, struct sg_table *sgt) { return -ENXIO; }
static inline void flush_kernel_vmap_range(void *vaddr, int size) {}
static inline void invalidate_kernel_vmap_range(void *vaddr, int size) {}
static inline int remap_vmalloc_range(struct vm_area_struct *vma, void *addr, unsigned long pgoff)
{ return -ENXIO; }
static inline int dma_mmap_pages(struct device *dev, struct vm_area_struct *vma, size_t size,
				 struct page *page) { return -ENXIO; }
#endif
