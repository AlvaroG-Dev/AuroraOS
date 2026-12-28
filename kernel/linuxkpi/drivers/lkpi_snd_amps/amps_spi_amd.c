/* SPDX-License-Identifier: GPL-2.0-only */
/* Controlador SPI de los chipsets de AMD: spi-amd.c de Linux, sin su platform_driver. */
#include <linux/module.h>
#include <linux/platform_device.h>
#undef module_platform_driver
#define module_platform_driver(d) \
	static const struct platform_driver *const amps_unused __maybe_unused = &d
#undef MODULE_LICENSE
#undef MODULE_AUTHOR
#undef MODULE_DESCRIPTION
#define MODULE_LICENSE(x)
#define MODULE_AUTHOR(x)
#define MODULE_DESCRIPTION(x)
#include <linux/iopoll.h>
#ifndef readw_poll_timeout
#define readw_poll_timeout(addr, val, cond, sleep_us, timeout_us) \
	readx_poll_timeout(readw, addr, val, cond, sleep_us, timeout_us)
#endif
#define device_get_match_data(d) NULL
#undef CONFIG_ACPI
#ifndef ACPI_PTR
#define ACPI_PTR(p) NULL
#endif
#include "spi-amd.c"

struct spi_controller *amps_amd_spi_new(void __iomem *base, int version, struct device *parent)
{
	struct spi_controller *c = devm_spi_alloc_host(parent, sizeof(struct amd_spi));
	struct amd_spi *a;

	if (!c)
		return ERR_PTR(-ENOMEM);
	a = spi_controller_get_devdata(c);
	a->io_remap_addr = base;
	a->version = version == 2 ? AMD_SPI_V2 : AMD_SPI_V1;
	amd_spi_probe_common(&c->dev, c);
	c->mem_ops = NULL;
	return c;
}
