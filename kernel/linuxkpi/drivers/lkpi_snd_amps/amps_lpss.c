/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Que es cada controlador I2C/SPI de Intel LPSS: la tabla de identificadores PCI, relojes y tiempos
 * de drivers/mfd/intel-lpss-pci.c de Linux, sin su driver.
 */
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/property.h>

/* software_node solo con enteros, que es lo que usa la tabla */
struct property_entry {
	const char *name;
	u32 value;
};
struct software_node {
	const char *name;
	const struct property_entry *properties;
};
#define PROPERTY_ENTRY_U32(n, v)	{ .name = (n), .value = (v) }
#define PROPERTY_ENTRY_BOOL(n)		{ .name = (n), .value = 1 }

#undef module_pci_driver
#define module_pci_driver(d) \
	static const struct pci_driver *const amps_unused __maybe_unused = &d
#undef MODULE_LICENSE
#undef MODULE_AUTHOR
#undef MODULE_DESCRIPTION
#undef MODULE_IMPORT_NS
#define MODULE_LICENSE(x)
#define MODULE_AUTHOR(x)
#define MODULE_DESCRIPTION(x)
#define MODULE_IMPORT_NS(x)
#define d3cold_delay d3hot_delay
#define pci_try_set_mwi(d) 0
#include "intel-lpss-pci.c"
#include <linux/io.h>
#include "amps.h"

int intel_lpss_probe(struct device *dev, const struct intel_lpss_platform_info *info) { return -ENODEV; }
void intel_lpss_remove(struct device *dev) { }
const struct dev_pm_ops intel_lpss_pm_ops;

static const struct intel_lpss_platform_info *info_of(struct pci_dev *pdev)
{
	const struct pci_device_id *id = pci_match_id(intel_lpss_pci_ids, pdev);

	return id ? (const void *)id->driver_data : NULL;
}

static u32 prop(const struct intel_lpss_platform_info *i, const char *name)
{
	const struct property_entry *p;

	for (p = i->swnode ? i->swnode->properties : NULL; p && p->name; p++)
		if (!strcmp(p->name, name))
			return p->value;
	return 0;
}

/* Reloj de entrada y, si es SPI, el tipo de SSP (0 si no lo es). */
int amps_lpss_info(struct pci_dev *pdev, unsigned long *clk, u32 *ssp_type)
{
	const struct intel_lpss_platform_info *i = info_of(pdev);

	if (!i)
		return -ENODEV;
	*clk = i->clk_rate;
	*ssp_type = prop(i, "intel,spi-pxa2xx-type");
	return 0;
}

void amps_lpss_i2c_timings(struct pci_dev *pdev, u32 *sda_hold, u32 *sda_fall, u32 *scl_fall)
{
	const struct intel_lpss_platform_info *i = info_of(pdev);

	*sda_hold = i ? prop(i, "i2c-sda-hold-time-ns") : 0;
	*sda_fall = i ? prop(i, "i2c-sda-falling-time-ns") : 0;
	*scl_fall = i ? prop(i, "i2c-scl-falling-time-ns") : 0;
}

#define LPSS_PRIV_CLK		0x200
#define LPSS_PRIV_CLK_UNITY	(BIT(31) | BIT(0) | 1 << 1 | 1 << 16)	/* activo, 1/1 */
#define LPSS_PRIV_RST		0x204
#define LPSS_PRIV_SSP		0x220

void amps_lpss_init(void __iomem *base, bool spi)
{
	/* como intel_lpss_init_dev() */
	writel(0, base + LPSS_PRIV_RST);
	writel(7, base + LPSS_PRIV_RST);
	readl(base + LPSS_PRIV_RST);
	writel(LPSS_PRIV_CLK_UNITY, base + LPSS_PRIV_CLK);
	if (spi)
		writel(BIT(0), base + LPSS_PRIV_SSP);
}
