#ifndef _LKPI_LINUX_OF_NET_H
#define _LKPI_LINUX_OF_NET_H
struct device_node;
struct net_device;
static inline int of_get_ethdev_address(struct device_node *np, struct net_device *dev) { return -ENODEV; }
#endif
