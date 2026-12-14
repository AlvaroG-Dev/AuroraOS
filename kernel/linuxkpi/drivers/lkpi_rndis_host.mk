# rndis_host.kur: drivers/net/usb/rndis_host.c de Linux sobre lkpi_usbcore + lkpi_usbnet.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/usb
LKPI_DRV_SRCS   := rndis_host.c
LKPI_DRV_CFLAGS := -include linux/hrtimer.h -include linux/netdevice.h -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
