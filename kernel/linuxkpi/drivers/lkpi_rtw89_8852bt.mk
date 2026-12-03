# rtw89_8852bt.kur: chip 8852bt de Realtek Wi-Fi 6/7 (rtw89), PCIe. Necesita lkpi_rtw89. Usa rtw8852b_common (lkpi_rtw89_8852b).
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/wireless/realtek/rtw89
LKPI_DRV_SRCS   := rtw8852bt.c rtw8852bt_rfk.c rtw8852bt_rfk_table.c rtw8852bte.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/wireless/realtek/rtw89 -include linux/hrtimer.h -include linux/netdevice.h -include linux/leds.h -include linux/pci.h -include linux/in.h \
  -DCONFIG_CFG80211=1 -DCONFIG_MAC80211=1 -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
