# mt7921e.kur: MediaTek MT7921/MT7922 (Wi-Fi 6/6E PCIe). Necesita lkpi_mt76 (nucleo comun).
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/wireless/mediatek/mt76
LKPI_DRV_SRCS   := mt7921/mac.c mt7921/mcu.c mt7921/main.c mt7921/init.c mt7921/pci.c mt7921/pci_mac.c mt7921/pci_mcu.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/wireless/mediatek/mt76 -I$(LKPI_LINUX)/drivers/net/wireless/mediatek/mt76/mt7921 \
  -include linux/hrtimer.h -include linux/netdevice.h -include linux/leds.h -include linux/pci.h -include linux/in.h -include linux/kthread.h -include linux/idr.h -include linux/of.h -include linux/usb.h -include kernel/linuxkpi/drivers/lkpi_mt7921e/lkpi_mt76_wrap.h \
  -DCONFIG_CFG80211=1 -DCONFIG_MAC80211=1 -DCONFIG_MT7921E=1 -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
LKPI_DRV_SEDEXPR := s/cb->jiffies/cb->mt76_cb_jiffies/g
