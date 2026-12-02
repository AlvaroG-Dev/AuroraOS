# sky2.kur: drivers/net/ethernet/marvell/sky2 (Marvell Yukon 2 88E80xx) de Linux sobre LinuxKPI-NET (Plan_Red.md).
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/ethernet/marvell
LKPI_DRV_SRCS   := sky2.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/ethernet/marvell -include linux/hrtimer.h -DCONFIG_PM_SLEEP=1
LKPI_DRV_INSTALL := linuxkpi
