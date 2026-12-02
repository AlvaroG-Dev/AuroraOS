# usbnet.kur: marco usbnet de Linux (drivers/net/usb/usbnet.c) sobre lkpi_usbcore.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/usb
LKPI_DRV_SRCS   := usbnet.c
LKPI_DRV_CFLAGS := -include linux/hrtimer.h -include linux/netdevice.h -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
