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
#include <linux/pci_ids.h>
#include <linux/pci_ids_real.h>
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

/* Marca temporal cruzada dispositivo/sistema (HDA con ART): no hay; get_device_system_crosststamp falla. */
struct system_device_crosststamp {
	ktime_t device;
	ktime_t sys_realtime;
	ktime_t sys_monoraw;
};
enum clocksource_ids { CSID_GENERIC = 0, CSID_X86_TSC_EARLY, CSID_X86_TSC, CSID_X86_KVM_CLK, CSID_X86_ART };
struct system_counterval_t {
	u64 cycles;
	int cs_id;
	bool use_nsecs;
};
typedef int (*lkpi_get_time_fn_t)(ktime_t *device_time, struct system_counterval_t *system_counterval,
				  void *ctx);
static inline int get_device_system_crosststamp(lkpi_get_time_fn_t fn, void *ctx, void *history,
						struct system_device_crosststamp *xtstamp)
{
	return -ENODEV;
}

/* Entrada (input): los codecs HDA solo crean dispositivos de teclas multimedia opcionales (silencio del
 * micro). La capa no los modela: input_allocate_device() devuelve NULL y los drivers lo toleran. */
#include <uapi/linux/input-event-codes.h>
struct input_dev {
	const char *name;
	const char *phys;
	struct { __u16 bustype, vendor, product, version; } id;
	struct device dev;
	unsigned long evbit[(EV_CNT + 63) / 64];
	unsigned long keybit[(KEY_CNT + 63) / 64];
	void *keycode;
	unsigned int keycodesize;
	unsigned int keycodemax;
};
static inline struct input_dev *input_allocate_device(void) { return NULL; }
static inline void input_free_device(struct input_dev *d) {}
static inline int input_register_device(struct input_dev *d) { return -ENODEV; }
static inline void input_unregister_device(struct input_dev *d) {}
static inline void input_set_capability(struct input_dev *d, unsigned int type, unsigned int code) {}
static inline void input_report_key(struct input_dev *d, unsigned int code, int value) {}
static inline void input_report_switch(struct input_dev *d, unsigned int code, int value) {}
static inline void input_sync(struct input_dev *d) {}
#define BUS_HOST 0x19

/* ACPI: los amplificadores por I2C/SPI descritos en ACPI (CS35L41/56, TAS2781) no se soportan; los codecs
 * HDA consultan estas funciones para decidir y reciben "no hay". */
#include <linux/acpi.h>
typedef void (*acpi_notify_handler)(acpi_handle handle, u32 event, void *data);
static inline struct acpi_device *acpi_dev_get_first_match_dev(const char *hid, const char *uid, s64 hrv)
{ return NULL; }
static inline void acpi_dev_put(struct acpi_device *adev) {}
static inline int i2c_acpi_client_count(struct acpi_device *adev) { return 0; }
#include <linux/ctype.h>
#include <linux/cleanup.h>
#ifndef __lkpi_snd_free_defs
#define __lkpi_snd_free_defs
DEFINE_FREE(fwnode_handle, struct fwnode_handle *, if (_T) fwnode_handle_put(_T))
DEFINE_FREE(acpi_dev_put, struct acpi_device *, if (_T) acpi_dev_put(_T))
#endif
struct snd_card;
void lkpi_snd_bridge_card_added(struct snd_card *card);
void lkpi_snd_bridge_card_removed(struct snd_card *card);
#endif
