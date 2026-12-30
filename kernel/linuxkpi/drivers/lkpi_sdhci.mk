# sdhci.kur: controlador SD Host estandar (sdhci.c) y su version PCI (sdhci-pci-core + O2Micro, GL9750,
# Arasan, DWC MSHC): la mayoria de lectores de tarjetas de portatil y el sdhci-pci de QEMU.
LKPI_SDHCI_BASES := sdhci sdhci-uhs2 cqhci-core sdhci-pci-core sdhci-pci-o2micro sdhci-pci-gli sdhci-pci-arasan sdhci-pci-dwc-mshc
include kernel/linuxkpi/drivers/lkpi_snd_cflags.mk
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/mmc/host
LKPI_DRV_SRCS   := $(addsuffix .c,$(LKPI_SDHCI_BASES))
LKPI_DRV_CFLAGS := -include kernel/linuxkpi/drivers/lkpi_mmc/prelude.h -include linux/pci_ids_real.h -include linux/hrtimer.h -DCONFIG_MMC_SDHCI_IO_ACCESSORS=1 -include linux/workqueue.h -include linux/bitmap.h -include linux/mm.h -I$(LKPI_LINUX)/drivers/mmc/host -DCONFIG_PM=1 -DCONFIG_PM_SLEEP=1
$(eval $(call LKPI_SND_MULTIINIT,lkpi_sdhci,sdhci sdhci-uhs2 sdhci-pci-core))
LKPI_DRV_INSTALL := linuxkpi
