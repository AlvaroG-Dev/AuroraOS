# bt.kur: motor HCI minimo sin sockets de Linux (Plan_Bluetooth.md B1); /dev/hciN con tramas H4.
LKPI_DRV_SRCDIR := kernel/linuxkpi/drivers/lkpi_bt
LKPI_DRV_SRCS   := hci.c
LKPI_DRV_LOCAL_SRCS := kernel/linuxkpi/drivers/lkpi_empty_init.c
LKPI_DRV_CFLAGS := -include linux/hrtimer.h -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
