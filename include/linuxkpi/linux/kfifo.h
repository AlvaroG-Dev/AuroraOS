#pragma once
/* kfifo minimo: cola circular de elementos tipados, un productor y un consumidor
 * sin bloqueo (como el original). Solo lo que usan los drivers portados. */
#include <linux/types.h>
#include <linux/slab.h>
#include <linux/log2.h>
#include <asm/barrier.h>

#define DECLARE_KFIFO_PTR(fifo, type) \
	struct { unsigned int in, out, mask; type *data; } fifo

#define kfifo_alloc(fifo, size, gfp) ({ \
	unsigned int __n = roundup_pow_of_two(size); \
	(fifo)->in = (fifo)->out = 0; \
	(fifo)->mask = __n - 1; \
	(fifo)->data = kmalloc_array(__n, sizeof(*(fifo)->data), gfp); \
	(fifo)->data ? 0 : -ENOMEM; })
#define kfifo_free(fifo) do { kfree((fifo)->data); (fifo)->data = NULL; (fifo)->mask = 0; } while (0)
#define kfifo_len(fifo) ((fifo)->in - (fifo)->out)
#define kfifo_is_empty(fifo) ((fifo)->in == (fifo)->out)
#define kfifo_is_full(fifo) (kfifo_len(fifo) > (fifo)->mask)
#define kfifo_put(fifo, val) ({ \
	unsigned int __ok = !kfifo_is_full(fifo); \
	if (__ok) { \
		(fifo)->data[(fifo)->in & (fifo)->mask] = (val); \
		smp_wmb(); \
		(fifo)->in++; \
	} \
	__ok; })
#define kfifo_get(fifo, valp) ({ \
	unsigned int __ok = !kfifo_is_empty(fifo); \
	if (__ok) { \
		smp_rmb(); \
		*(valp) = (fifo)->data[(fifo)->out & (fifo)->mask]; \
		smp_wmb(); \
		(fifo)->out++; \
	} \
	__ok; })
#define kfifo_reset(fifo) do { (fifo)->in = (fifo)->out = 0; } while (0)
