# atl1c.kur: drivers/net/ethernet/atheros/atl1c (Atheros AR8131/8132/8151/8152/8161 L1C/L2C) de Linux sobre LinuxKPI-NET (Plan_Red.md).
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/ethernet/atheros/atl1c
LKPI_DRV_SRCS   := atl1c_main.c atl1c_hw.c atl1c_ethtool.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/ethernet/atheros/atl1c -include linux/hrtimer.h -DCONFIG_PM_SLEEP=1
LKPI_DRV_INSTALL := linuxkpi
