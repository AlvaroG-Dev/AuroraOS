/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LKPI_LINUX_APPLE_GMUX_H
#define _LKPI_LINUX_APPLE_GMUX_H
#include <linux/types.h>
static inline bool apple_gmux_present(void) { return false; }
static inline bool apple_gmux_detect(void *pnp_dev, bool *indexed_ret) { return false; }
#endif
