# mt7925e.kur: MediaTek MT7925 (Wi-Fi 7 PCIe). Necesita lkpi_mt76 (nucleo comun).
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/wireless/mediatek/mt76
LKPI_DRV_SRCS   := mt7925/mac.c mt7925/mcu.c mt7925/main.c mt7925/init.c mt7925/pci.c mt7925/pci_mac.c mt7925/pci_mcu.c
LKPI_DRV_LOCAL_SRCS := kernel/linuxkpi/drivers/lkpi_mt7925e/stubs.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/wireless/mediatek/mt76 -I$(LKPI_LINUX)/drivers/net/wireless/mediatek/mt76/mt7925 \
  -include linux/hrtimer.h -include linux/netdevice.h -include linux/leds.h -include linux/pci.h -include linux/in.h -include linux/kthread.h -include linux/idr.h -include linux/of.h -include linux/usb.h -include kernel/linuxkpi/drivers/lkpi_mt7921e/lkpi_mt76_wrap.h \
  -DCONFIG_CFG80211=1 -DCONFIG_MAC80211=1 -DCONFIG_MT7925E=1 -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
LKPI_DRV_SEDEXPR := s/cb->jiffies/cb->mt76_cb_jiffies/g
