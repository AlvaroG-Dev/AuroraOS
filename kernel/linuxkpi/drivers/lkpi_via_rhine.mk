# via_rhine.kur: drivers/net/ethernet/via/via-rhine (VIA Rhine) de Linux sobre LinuxKPI-NET (Plan_Red.md).
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/ethernet/via
LKPI_DRV_SRCS   := via-rhine.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/ethernet/via -include linux/hrtimer.h -DCONFIG_PM_SLEEP=1
LKPI_DRV_INSTALL := linuxkpi
