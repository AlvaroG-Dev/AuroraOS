# btsim.kur: controlador Bluetooth simulado (prueba de lkpi_bt + aurora-bt en QEMU, que no
# emula ningun chip BT). No se autocarga: lkpi.load=linuxkpi,lkpi_bt,lkpi_btsim
LKPI_DRV_SRCDIR := kernel/linuxkpi/drivers/lkpi_btsim
LKPI_DRV_SRCS   := btsim.c
LKPI_DRV_CFLAGS := -include linux/hrtimer.h -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
