# bnx2.kur: drivers/net/ethernet/broadcom/bnx2 (Broadcom NetXtreme II 5706/5708/5709) de Linux sobre LinuxKPI-NET (Plan_Red.md).
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/ethernet/broadcom
LKPI_DRV_SRCS   := bnx2.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/ethernet/broadcom -include linux/hrtimer.h -DCONFIG_PM_SLEEP=1
LKPI_DRV_INSTALL := linuxkpi
