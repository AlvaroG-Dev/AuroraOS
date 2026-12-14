# e100.kur: drivers/net/ethernet/intel/e100 (Intel PRO/100) de Linux sobre LinuxKPI-NET (Plan_Red.md).
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/ethernet/intel
LKPI_DRV_SRCS   := e100.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/ethernet/intel -include linux/hrtimer.h -DCONFIG_PM_SLEEP=1
LKPI_DRV_INSTALL := linuxkpi
