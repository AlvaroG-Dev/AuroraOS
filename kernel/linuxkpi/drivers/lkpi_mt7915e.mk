# mt7915e.kur: MediaTek MT7915/MT7916 (Wi-Fi 6 PCIe). Necesita lkpi_mt76 (nucleo comun).
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/wireless/mediatek/mt76
LKPI_DRV_SRCS   := mt7915/pci.c mt7915/init.c mt7915/dma.c mt7915/eeprom.c mt7915/main.c mt7915/mcu.c mt7915/mac.c mt7915/mmio.c
LKPI_DRV_LOCAL_SRCS := kernel/linuxkpi/drivers/lkpi_mt7915e/stubs.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/wireless/mediatek/mt76 -I$(LKPI_LINUX)/drivers/net/wireless/mediatek/mt76/mt7915 \
  -include linux/hrtimer.h -include linux/netdevice.h -include linux/leds.h -include linux/pci.h -include linux/in.h -include linux/kthread.h -include linux/idr.h -include linux/of.h -include linux/usb.h -include kernel/linuxkpi/drivers/lkpi_mt7915e/lkpi_mt7915_wrap.h \
  -DCONFIG_CFG80211=1 -DCONFIG_MAC80211=1 -DCONFIG_MT7915E=1 -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
LKPI_DRV_SEDEXPR := s/msta->jiffies/msta->mt76_sta_jiffies/g
