# smsc95xx.kur: drivers/net/usb/smsc95xx.c de Linux sobre lkpi_usbcore + lkpi_usbnet.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/usb
LKPI_DRV_SRCS   := smsc95xx.c
LKPI_DRV_CFLAGS := -include net/checksum.h -include linux/hrtimer.h -include linux/netdevice.h -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
