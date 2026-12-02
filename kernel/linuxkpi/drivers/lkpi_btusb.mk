# btusb.kur: controladores Bluetooth USB (btusb + btintel/btbcm/btrtl/btmtk/btqca) sobre lkpi_usbcore y lkpi_bt.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/bluetooth
LKPI_DRV_SRCS   := btusb.c btintel.c btbcm.c btrtl.c btmtk.c btqca.c
LKPI_DRV_CFLAGS := -include linux/hrtimer.h -include linux/netdevice.h -include linux/usb.h -Wno-override-init \
  -DCONFIG_BT=1 -DCONFIG_BT_BREDR=1 -DCONFIG_BT_LE=1 -DCONFIG_BT_INTEL=1 -DCONFIG_BT_BCM=1 -DCONFIG_BT_RTL=1 \
  -DCONFIG_BT_MTK=1 -DCONFIG_BT_QCA=1 -DCONFIG_BT_HCIBTUSB_BCM=1 -DCONFIG_BT_HCIBTUSB_MTK=1 -DCONFIG_BT_HCIBTUSB_RTL=1
LKPI_DRV_INSTALL := linuxkpi
