/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LKPI_LINUX_UIO_H
#define _LKPI_LINUX_UIO_H
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/minmax.h>
#include <linux/string.h>
struct iovec { void __user *iov_base; size_t iov_len; };
struct kvec { void *iov_base; size_t iov_len; };
enum iter_type { ITER_UBUF, ITER_IOVEC, ITER_KVEC, ITER_BVEC };
#define ITER_SOURCE	1
#define ITER_DEST	0
/*
 * Iterador de Linux con los tipos que usan los drivers de la capa: un unico
 * buffer de usuario (ITER_UBUF), una tabla de iovec de usuario y una de kvec
 * del nucleo. Sin bvec ni xarray.
 */
struct iov_iter {
	u8 iter_type;
	bool data_source;
	size_t iov_offset;
	size_t count;
	union {
		const struct iovec *__iov;
		const struct kvec *kvec;
		void __user *ubuf;
	};
	unsigned long nr_segs;
};
static inline void iov_iter_ubuf(struct iov_iter *i, unsigned int direction, void __user *buf, size_t count)
{
	i->iter_type = ITER_UBUF;
	i->data_source = direction;
	i->ubuf = buf;
	i->iov_offset = 0;
	i->nr_segs = 1;
	i->count = count;
}
static inline int import_ubuf(int rw, void __user *buf, size_t len, struct iov_iter *i)
{
	if (len > (size_t)0x7ffffffff000UL)
		return -EFAULT;
	iov_iter_ubuf(i, rw, buf, len);
	return 0;
}
static inline void iov_iter_kvec(struct iov_iter *i, unsigned int direction, const struct kvec *kvec,
				 unsigned long nr_segs, size_t count)
{
	i->iter_type = ITER_KVEC;
	i->data_source = direction;
	i->kvec = kvec;
	i->iov_offset = 0;
	i->nr_segs = nr_segs;
	i->count = count;
}
static inline void iov_iter_init(struct iov_iter *i, unsigned int direction, const struct iovec *iov,
				 unsigned long nr_segs, size_t count)
{
	i->iter_type = ITER_IOVEC;
	i->data_source = direction;
	i->__iov = iov;
	i->iov_offset = 0;
	i->nr_segs = nr_segs;
	i->count = count;
}
static inline bool iter_is_ubuf(const struct iov_iter *i) { return i->iter_type == ITER_UBUF; }
static inline bool iter_is_iovec(const struct iov_iter *i) { return i->iter_type == ITER_IOVEC; }
static inline bool user_backed_iter(const struct iov_iter *i)
{
	return i->iter_type == ITER_UBUF || i->iter_type == ITER_IOVEC;
}
static inline const struct iovec *iter_iov(const struct iov_iter *i)
{
	return i->__iov;
}
static inline size_t iov_iter_count(const struct iov_iter *i) { return i->count; }
static inline void iov_iter_truncate(struct iov_iter *i, u64 count)
{
	if (i->count > count)
		i->count = count;
}

/* Avanza `bytes` (como iov_iter_advance, sin retroceder). */
static inline void iov_iter_advance(struct iov_iter *i, size_t bytes)
{
	if (bytes > i->count)
		bytes = i->count;
	i->count -= bytes;
	if (i->iter_type == ITER_UBUF) {
		i->iov_offset += bytes;
		return;
	}
	i->iov_offset += bytes;
	if (i->iter_type == ITER_IOVEC) {
		while (i->nr_segs && i->iov_offset >= i->__iov->iov_len) {
			i->iov_offset -= i->__iov->iov_len;
			i->__iov++;
			i->nr_segs--;
		}
	} else if (i->iter_type == ITER_KVEC) {
		while (i->nr_segs && i->iov_offset >= i->kvec->iov_len) {
			i->iov_offset -= i->kvec->iov_len;
			i->kvec++;
			i->nr_segs--;
		}
	}
}

/* Copia hasta `bytes` entre `addr` (nucleo) y el iterador. Devuelve lo copiado. */
static inline size_t __lkpi_iter_copy(void *addr, size_t bytes, struct iov_iter *i, bool to_iter)
{
	size_t done = 0;

	if (bytes > i->count)
		bytes = i->count;
	while (done < bytes) {
		size_t n, left;
		void *base;
		size_t seg_len;

		if (i->iter_type == ITER_UBUF) {
			base = (char __force *)i->ubuf + i->iov_offset;
			seg_len = i->count;
		} else if (i->iter_type == ITER_IOVEC) {
			if (!i->nr_segs)
				break;
			base = (char __force *)i->__iov->iov_base + i->iov_offset;
			seg_len = i->__iov->iov_len - i->iov_offset;
		} else {
			if (!i->nr_segs)
				break;
			base = (char *)i->kvec->iov_base + i->iov_offset;
			seg_len = i->kvec->iov_len - i->iov_offset;
		}
		n = min(bytes - done, seg_len);
		if (!n) {
			iov_iter_advance(i, 0);
			break;
		}
		if (i->iter_type == ITER_KVEC) {
			if (to_iter)
				memcpy(base, (char *)addr + done, n);
			else
				memcpy((char *)addr + done, base, n);
			left = 0;
		} else if (to_iter) {
			left = copy_to_user((void __user *)base, (char *)addr + done, n);
		} else {
			left = copy_from_user((char *)addr + done, (const void __user *)base, n);
		}
		done += n - left;
		iov_iter_advance(i, n - left);
		if (left)
			break;
	}
	return done;
}
static inline size_t copy_to_iter(const void *addr, size_t bytes, struct iov_iter *i)
{
	return __lkpi_iter_copy((void *)addr, bytes, i, true);
}
static inline size_t copy_from_iter(void *addr, size_t bytes, struct iov_iter *i)
{
	return __lkpi_iter_copy(addr, bytes, i, false);
}
#endif
