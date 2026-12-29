# rtsx_pci.kur: nucleo del lector de tarjetas Realtek PCIe (rtsx_pcr + RTS5209/5227/5229/5249/5260/
# 5261/5228/5264/RTL8411) de drivers/misc/cardreader. Crea los dispositivos mfd rtsx_pci_sdmmc.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/misc/cardreader
LKPI_DRV_SRCS   := rtsx_pcr.c rts5209.c rts5229.c rtl8411.c rts5227.c rts5249.c rts5260.c rts5261.c rts5228.c rts5264.c
LKPI_DRV_CFLAGS := -include linux/hrtimer.h -include linux/workqueue.h -include linux/bitmap.h -include linux/pm_runtime.h -include linux/mm.h -I$(LKPI_LINUX)/drivers/misc/cardreader -DCONFIG_PM=1 -DCONFIG_PM_SLEEP=1
LKPI_DRV_INSTALL := linuxkpi
