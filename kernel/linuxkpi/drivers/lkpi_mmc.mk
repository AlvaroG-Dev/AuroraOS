# mmc.kur: nucleo MMC/SD/SDIO de Linux (drivers/mmc/core) sin la capa de bloques de Linux: en su lugar
# lkpi_mmc/blk.c registra cada tarjeta MMC/SD como block_device de Aurora (/dev/mmcblkN).
include kernel/linuxkpi/drivers/lkpi_snd_cflags.mk
LKPI_MMC_BASES := core bus host mmc mmc_ops sd sd_ops sd_uhs2 sdio sdio_ops sdio_cis sdio_bus sdio_io sdio_irq
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/mmc/core
LKPI_DRV_SRCS   := $(addsuffix .c,$(LKPI_MMC_BASES))
LKPI_DRV_CFLAGS := -include kernel/linuxkpi/drivers/lkpi_mmc/prelude.h -include linux/hrtimer.h -include linux/workqueue.h -include linux/bitmap.h -include linux/pm_runtime.h -include linux/mm.h -I$(LKPI_LINUX)/drivers/mmc/core -DCONFIG_PM=1 -DCONFIG_PM_SLEEP=1
LKPI_DRV_LOCAL_SRCS := kernel/linuxkpi/drivers/lkpi_mmc/blk.c kernel/linuxkpi/drivers/lkpi_mmc/stubs.c
$(eval $(call LKPI_SND_MULTIINIT,lkpi_mmc,core blk))
LKPI_DRV_INSTALL := linuxkpi
