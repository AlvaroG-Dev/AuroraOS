/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LKPI_LINUX_GENALLOC_H
#define _LKPI_LINUX_GENALLOC_H
/* Sin gen_pool: las rutas que lo usan (IRAM de SoC) no se compilan (CONFIG_GENERIC_ALLOCATOR sin definir). */
struct gen_pool;
#endif
