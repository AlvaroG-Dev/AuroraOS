# mei.kur: Intel Management Engine Interface (HECI): nucleo (drivers/misc/mei) + controlador PCI
# pci-me/hw-me de Linux. Expone /dev/meiN y el bus mei_cl_bus. Intel ME (8086:8c3a y familia).
include kernel/linuxkpi/drivers/lkpi_snd_cflags.mk
LKPI_MEI_BASES := init hbm interrupt client main dma-ring bus bus-fixup hw-me pci-me
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/misc/mei
LKPI_DRV_SRCS   := $(addsuffix .c,$(LKPI_MEI_BASES)) mei-trace.c
LKPI_DRV_CFLAGS := -include linux/hrtimer.h -include linux/workqueue.h -include linux/idr.h -include linux/bitmap.h -include linux/pm_runtime.h -include linux/mm.h -include kernel/linuxkpi/drivers/lkpi_mei/prelude.h -include linux/mei.h -I$(LKPI_LINUX)/drivers/misc/mei -DCONFIG_PM_SLEEP=1 -DCONFIG_PM=1
$(eval $(call LKPI_SND_MULTIINIT,lkpi_mei,main pci-me))
LKPI_DRV_INSTALL := linuxkpi
