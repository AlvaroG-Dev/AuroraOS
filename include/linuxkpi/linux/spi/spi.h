/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LKPI_LINUX_SPI_SPI_H
#define _LKPI_LINUX_SPI_SPI_H
/* Sin bus SPI: solo los tipos y consultas ACPI que los codecs HDA usan para decidir amplificadores. */
#include <linux/types.h>
#include <linux/device.h>
struct acpi_device;
struct spi_device { struct device dev; };
#ifdef LKPI_ACPI_DEV
int lkpi_acpi_count_serial(struct acpi_device *adev, bool spi);
static inline int acpi_spi_count_resources(struct acpi_device *adev) { return lkpi_acpi_count_serial(adev, true); }
#else
static inline int acpi_spi_count_resources(struct acpi_device *adev) { return 0; }
#endif
#endif
