# vmxnet3.kur: NIC paravirtual de VMware (VMware Workstation/ESXi/VirtualBox-vmx), con page_pool propio y XDP deshabilitado.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/vmxnet3
LKPI_DRV_SRCS   := vmxnet3_drv.c vmxnet3_ethtool.c vmxnet3_xdp.c
LKPI_DRV_CFLAGS := -include linux/hrtimer.h -include linux/netdevice.h -include linux/pci.h -include linux/in.h -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
