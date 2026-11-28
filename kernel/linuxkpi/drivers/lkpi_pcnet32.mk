# pcnet32.kur: drivers/net/ethernet/amd/pcnet32 (AMD PCnet, QEMU/VirtualBox) de Linux sobre LinuxKPI-NET (Plan_Red.md).
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/ethernet/amd
LKPI_DRV_SRCS   := pcnet32.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/ethernet/amd -include linux/hrtimer.h -DCONFIG_PM_SLEEP=1
LKPI_DRV_INSTALL := linuxkpi
