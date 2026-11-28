# rtw88.kur: nucleo + bus PCIe de Realtek Wi-Fi 5 (rtw88) sobre mac80211 (Plan_Red.md).
# Los chips son modulos aparte (lkpi_rtw88_8822b/8822c/8821c/8723d). Sin debugfs, LEDs ni WoW.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/wireless/realtek/rtw88
LKPI_DRV_SRCS   := main.c mac80211.c util.c debug.c tx.c rx.c mac.c phy.c coex.c efuse.c fw.c ps.c sec.c bf.c sar.c regd.c pci.c
LKPI_DRV_LOCAL_SRCS := kernel/linuxkpi/drivers/lkpi_empty_init.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/wireless/realtek/rtw88 -include linux/hrtimer.h -include linux/netdevice.h -include linux/leds.h \
  -DCONFIG_CFG80211=1 -DCONFIG_MAC80211=1 -DCONFIG_RTW88_8822B=1 -DCONFIG_RTW88_8822C=1 -DCONFIG_RTW88_8821C=1 -DCONFIG_RTW88_8723D=1 -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
