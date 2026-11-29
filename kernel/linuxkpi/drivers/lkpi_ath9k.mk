# ath9k.kur: Atheros AR5008/AR9002/AR9003 (802.11n PCI/PCIe) = ath (comun) + ath9k_hw + ath9k_common + ath9k en un modulo.
# Sin debugfs, WoW ni Bluetooth coex.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/wireless/ath
LKPI_DRV_SRCS   := main.c regd.c hw.c key.c dfs_pattern_detector.c dfs_pri_detector.c \
  ath9k/ar9002_hw.c ath9k/ar9003_hw.c ath9k/hw.c ath9k/ar9003_phy.c ath9k/ar9002_phy.c ath9k/ar5008_phy.c \
  ath9k/ar9002_calib.c ath9k/ar9003_calib.c ath9k/calib.c ath9k/eeprom.c ath9k/eeprom_def.c ath9k/eeprom_4k.c \
  ath9k/eeprom_9287.c ath9k/ani.c ath9k/mac.c ath9k/ar9002_mac.c ath9k/ar9003_mac.c ath9k/ar9003_eeprom.c ath9k/ar9003_paprd.c \
  ath9k/common.c ath9k/common-init.c ath9k/common-beacon.c \
  ath9k/beacon.c ath9k/gpio.c ath9k/init.c ath9k/main.c ath9k/recv.c ath9k/xmit.c ath9k/link.c ath9k/antenna.c ath9k/channel.c ath9k/pci.c
LKPI_DRV_LOCAL_SRCS :=
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/wireless/ath -I$(LKPI_LINUX)/drivers/net/wireless/ath/ath9k \
  -include linux/hrtimer.h -include linux/netdevice.h -include linux/leds.h -include linux/pci.h -include linux/in.h -include linux/of.h \
  -DCONFIG_CFG80211=1 -DCONFIG_MAC80211=1 -DCONFIG_ATH9K_PCI=1 -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
LKPI_DRV_SEDEXPR := s/^module_init(ath9k_cmn_init);//;s/^module_exit(ath9k_cmn_exit);//
