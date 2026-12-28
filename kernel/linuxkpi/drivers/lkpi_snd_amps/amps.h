/* SPDX-License-Identifier: GPL-2.0-only */
/* Piezas propias de lkpi_snd_amps.kur. */
#ifndef _LKPI_AMPS_H
#define _LKPI_AMPS_H
#include <linux/acpi.h>
#include <linux/types.h>
#include "../../../acpi_crs.h"

struct spi_controller;
struct intel_pinctrl_soc_data;

/* amps_pins_intel.c: tabla de GPIO del controlador `hid` (y `uid` si hay varios), o NULL */
const struct intel_pinctrl_soc_data *amps_intel_soc(const char *hid, const char *uid);

/* amps_spi.c: controlador SPI de la ruta ACPI `path`, creado la primera vez. ERR_PTR si no se sabe usar. */
struct spi_controller *amps_spi_get(const char *path);
struct spi_device;
struct spi_device *amps_spi_new(struct spi_controller *ctlr, const char *modalias, const char *name,
				const struct acpi_crs_item *res, struct acpi_device *adev);
void amps_spi_del(struct spi_device *spi);
void amps_spi_exit(void);

/* amps_bus.c: dispositivo PCI que corresponde al controlador ACPI `path` (Intel LPSS), o NULL */
struct pci_dev *amps_pci_of(const char *path);
/* registros propios de Intel LPSS (BAR0 + 0x200): saca el bloque del reset y pone el reloj sin dividir */
void amps_lpss_init(void __iomem *base, bool spi);
#endif
