# mii.kur: drivers/net/mii.c de Linux (generic MII: mii_link_ok, mii_ethtool_*, ...) para los
# drivers de red antiguos (8139, pcnet32, e100, via-rhine). Se carga antes que ellos.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net
LKPI_DRV_SRCS   := mii.c
LKPI_DRV_CFLAGS := -include linux/hrtimer.h
LKPI_DRV_INSTALL := linuxkpi
LKPI_DRV_LOCAL_SRCS := kernel/linuxkpi/drivers/lkpi_mii/glue.c
