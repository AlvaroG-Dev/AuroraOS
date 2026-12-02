# rtw89_8852b.kur: chip 8852b de Realtek Wi-Fi 6/7 (rtw89), PCIe. Necesita lkpi_rtw89. Incluye rtw8852b_common.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/wireless/realtek/rtw89
LKPI_DRV_SRCS   := rtw8852b_common.c rtw8852b.c rtw8852b_table.c rtw8852b_rfk.c rtw8852b_rfk_table.c rtw8852be.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/wireless/realtek/rtw89 -include linux/hrtimer.h -include linux/netdevice.h -include linux/leds.h -include linux/pci.h -include linux/in.h \
  -DCONFIG_CFG80211=1 -DCONFIG_MAC80211=1 -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
