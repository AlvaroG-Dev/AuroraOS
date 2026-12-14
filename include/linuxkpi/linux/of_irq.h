#ifndef LKPI_OF_IRQ_H
#define LKPI_OF_IRQ_H
struct device_node;
struct device;
struct resource;
static inline int of_address_to_resource(struct device_node *dev, int index, struct resource *r) { return -ENODEV; }
static inline const void *of_device_get_match_data(const struct device *dev) { return NULL; }
static inline unsigned int irq_of_parse_and_map(struct device_node *node, int index) { return 0; }
#endif
