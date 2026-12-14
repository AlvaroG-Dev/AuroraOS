# 8139cp.kur: drivers/net/ethernet/realtek/8139cp (RTL8139C+) de Linux sobre LinuxKPI-NET (Plan_Red.md).
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/ethernet/realtek
LKPI_DRV_SRCS   := 8139cp.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/ethernet/realtek -include linux/hrtimer.h -DCONFIG_PM_SLEEP=1
LKPI_DRV_INSTALL := linuxkpi
