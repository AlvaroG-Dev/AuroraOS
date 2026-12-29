# rtsx_sdmmc.kur: host MMC/SD del lector de tarjetas Realtek PCIe (drivers/mmc/host/rtsx_pci_sdmmc.c).
# Necesita lkpi_rtsx_pci (crea el dispositivo mfd rtsx_pci_sdmmc) y lkpi_mmc.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/mmc/host
LKPI_DRV_SRCS   := rtsx_pci_sdmmc.c
LKPI_DRV_CFLAGS := -include kernel/linuxkpi/drivers/lkpi_mmc/prelude.h -include linux/hrtimer.h -include linux/workqueue.h -include linux/bitmap.h -include linux/mm.h -I$(LKPI_LINUX)/drivers/mmc/host -I$(LKPI_LINUX)/drivers/misc/cardreader -DCONFIG_PM=1 -DCONFIG_PM_SLEEP=1
LKPI_DRV_INSTALL := linuxkpi
