// SPDX-License-Identifier: GPL-2.0-only
/*
 * MFD minimo (drivers/mfd/mfd-core.c de Linux, sin device tree, ACPI ni
 * regulators): cada celda pasa a ser un platform_device hijo con su
 * platform_data copiada. Lo usan los lectores de tarjetas Realtek (rtsx_pcr
 * crea rtsx_pci_sdmmc y rtsx_pci_ms).
 */
#include <linux/kernel.h>
#include <linux/export.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/mfd/core.h>
#include "base.h"

static int mfd_add_device(struct device *parent, int id, const struct mfd_cell *cell,
			  struct resource *mem_base)
{
	struct platform_device *pdev;
	struct mfd_cell *copy;
	struct resource *res = NULL;
	int ret = -ENOMEM, r;

	pdev = platform_device_alloc(cell->name, id + cell->id);
	if (!pdev)
		return ret;
	copy = kmemdup(cell, sizeof(*cell), GFP_KERNEL);
	if (!copy)
		goto fail_alloc;
	pdev->mfd_cell = copy;
	pdev->dev.parent = parent;
	if (cell->pdata_size) {
		ret = platform_device_add_data(pdev, cell->platform_data, cell->pdata_size);
		if (ret)
			goto fail_alloc;
	}
	if (cell->num_resources) {
		res = kcalloc(cell->num_resources, sizeof(*res), GFP_KERNEL);
		if (!res) {
			ret = -ENOMEM;
			goto fail_alloc;
		}
		for (r = 0; r < cell->num_resources; r++) {
			res[r] = cell->resources[r];
			if (mem_base && (res[r].flags & IORESOURCE_MEM)) {
				res[r].parent = mem_base;
				res[r].start = mem_base->start + cell->resources[r].start;
				res[r].end = mem_base->start + cell->resources[r].end;
			}
		}
		ret = platform_device_add_resources(pdev, res, cell->num_resources);
		if (ret)
			goto fail_alloc;
	}
	ret = platform_device_add(pdev);
	if (ret)
		goto fail_alloc;
	kfree(res);
	return 0;
fail_alloc:
	kfree(res);
	kfree(pdev->mfd_cell);
	pdev->mfd_cell = NULL;
	platform_device_put(pdev);
	return ret;
}

int mfd_add_devices(struct device *parent, int id, const struct mfd_cell *cells, int n_devs,
		    struct resource *mem_base, int irq_base, struct irq_domain *irq_domain)
{
	int i, ret = 0;

	for (i = 0; i < n_devs; i++) {
		ret = mfd_add_device(parent, id, cells + i, mem_base);
		if (ret)
			break;
	}
	if (ret)
		mfd_remove_devices(parent);
	return ret;
}
EXPORT_SYMBOL(mfd_add_devices);

static int mfd_remove_child(struct device *dev, void *data)
{
	if (dev->bus == &platform_bus_type) {
		struct platform_device *pdev = to_platform_device(dev);

		if (pdev->mfd_cell) {
			kfree(pdev->mfd_cell);
			pdev->mfd_cell = NULL;
			platform_device_unregister(pdev);
		}
	}
	return 0;
}

void mfd_remove_devices(struct device *parent)
{
	device_for_each_child_reverse(parent, NULL, mfd_remove_child);
}
EXPORT_SYMBOL(mfd_remove_devices);
