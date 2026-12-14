# dm9601.kur: drivers/net/usb/dm9601.c de Linux sobre lkpi_usbcore + lkpi_usbnet.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/usb
LKPI_DRV_SRCS   := dm9601.c
LKPI_DRV_CFLAGS := -include linux/hrtimer.h -include linux/netdevice.h -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
