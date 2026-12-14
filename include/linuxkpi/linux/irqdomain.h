#pragma once
/* IRQ domains minimos: los PHY de AuroraOS se sondean (phy.c), asi que las
 * interrupciones de dominio son numeros que nunca se disparan. Lo justo para smsc95xx. */
#include <linux/types.h>
#include <linux/slab.h>
#include <linux/irq.h>
#include <linux/property.h>

struct irq_domain { unsigned int size; void *host_data; };
struct irq_domain_ops { int dummy; };
extern const struct irq_domain_ops irq_domain_simple_ops;

static inline struct fwnode_handle *irq_domain_alloc_named_fwnode(const char *name)
{ return kzalloc(sizeof(struct fwnode_handle), GFP_KERNEL); }
static inline void irq_domain_free_fwnode(struct fwnode_handle *fw) { kfree(fw); }
static inline struct irq_domain *irq_domain_create_linear(struct fwnode_handle *fw, unsigned int size,
		const struct irq_domain_ops *ops, void *host_data)
{
	struct irq_domain *d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (d) { d->size = size; d->host_data = host_data; }
	return d;
}
static inline void irq_domain_remove(struct irq_domain *d) { kfree(d); }
static inline unsigned int irq_create_mapping(struct irq_domain *d, unsigned long hwirq) { return 0x7000 + (unsigned int)hwirq; }
static inline unsigned int irq_find_mapping(struct irq_domain *d, unsigned long hwirq) { return 0x7000 + (unsigned int)hwirq; }
static inline void irq_dispose_mapping(unsigned int virq) { }
static inline int generic_handle_domain_irq(struct irq_domain *d, unsigned long hwirq) { return 0; }
