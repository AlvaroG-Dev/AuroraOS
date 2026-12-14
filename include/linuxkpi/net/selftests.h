/* SPDX-License-Identifier: GPL-2.0 */
/* Autotests de ethtool (net/core/selftests.c): no se implementan. */
#ifndef _NET_SELFTESTS
#define _NET_SELFTESTS
#include <linux/ethtool.h>
struct net_device;
static inline void net_selftest(struct net_device *ndev, struct ethtool_test *etest, u64 *buf)
{
	etest->flags |= ETH_TEST_FL_FAILED;
}
static inline void net_selftest_get_strings(u8 *data) { }
static inline int net_selftest_get_count(void) { return 0; }
#endif
