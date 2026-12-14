# rtw88_8723d.kur: chip 8723d de Realtek Wi-Fi 5 (rtw88), PCIe. Necesita lkpi_rtw88.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/wireless/realtek/rtw88
LKPI_DRV_SRCS   := rtw8723x.c rtw8723d.c rtw8723d_table.c rtw8723de.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/wireless/realtek/rtw88 -include linux/hrtimer.h -include linux/netdevice.h -include linux/leds.h \
  -DCONFIG_CFG80211=1 -DCONFIG_MAC80211=1 -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
