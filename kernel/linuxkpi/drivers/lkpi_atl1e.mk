# atl1e.kur: drivers/net/ethernet/atheros/atl1e (Atheros L1E AR8121/8113/8114) de Linux sobre LinuxKPI-NET (Plan_Red.md).
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/ethernet/atheros/atl1e
LKPI_DRV_SRCS   := atl1e_main.c atl1e_hw.c atl1e_ethtool.c atl1e_param.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/ethernet/atheros/atl1e -include linux/hrtimer.h -DCONFIG_PM_SLEEP=1
LKPI_DRV_INSTALL := linuxkpi
