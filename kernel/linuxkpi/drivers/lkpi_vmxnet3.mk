# vmxnet3.kur: drivers/net/vmxnet3 (VMware, tambien QEMU) de Linux sobre LinuxKPI-NET (Plan_Red.md).
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/vmxnet3
LKPI_DRV_SRCS   := vmxnet3_drv.c vmxnet3_ethtool.c vmxnet3_xdp.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/vmxnet3 -include linux/hrtimer.h
LKPI_DRV_INSTALL := linuxkpi
