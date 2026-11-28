# asix.kur: drivers/net/usb/asix_devices.c asix_common.c ax88172a.c de Linux sobre lkpi_usbcore + lkpi_usbnet.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/usb
LKPI_DRV_SRCS   := asix_devices.c asix_common.c ax88172a.c
LKPI_DRV_CFLAGS := -include linux/hrtimer.h -include linux/netdevice.h -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
