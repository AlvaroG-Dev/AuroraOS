# usbcore.kur: API de USB de Linux (linux/usb.h) sobre el bus USB de Aurora (kernel/usb/usb_lkpi.c).
LKPI_DRV_SRCDIR := kernel/linuxkpi/drivers/lkpi_usbcore
LKPI_DRV_SRCS   := usbcore.c
LKPI_DRV_CFLAGS := -include linux/hrtimer.h -include linux/netdevice.h
LKPI_DRV_INSTALL := linuxkpi
