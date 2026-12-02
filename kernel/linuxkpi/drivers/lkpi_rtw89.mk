# rtw89.kur: nucleo + bus PCIe de Realtek Wi-Fi 6/6E/7 (rtw89) sobre mac80211 (Plan_Red.md).
# Los chips son modulos aparte (lkpi_rtw89_8852a/8852b/8852c/8851b/8852bt/8922a). Sin debugfs ni WoW.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/wireless/realtek/rtw89
LKPI_DRV_SRCS   := core.c mac80211.c mac.c mac_be.c phy.c phy_be.c fw.c cam.c efuse.c efuse_be.c regd.c sar.c coex.c ps.c chan.c ser.c util.c pci.c pci_be.c
LKPI_DRV_LOCAL_SRCS := kernel/linuxkpi/drivers/lkpi_empty_init.c kernel/linuxkpi/drivers/lkpi_rtw89/acpi_stub.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/wireless/realtek/rtw89 -include linux/hrtimer.h -include linux/netdevice.h -include linux/leds.h -include linux/pci.h -include linux/in.h -I$(LKPI_LINUX)/drivers/net/wireless/realtek/rtw89 \
  -DCONFIG_CFG80211=1 -DCONFIG_MAC80211=1 -DCONFIG_RTW89_8852A=1 -DCONFIG_RTW89_8852B=1 -DCONFIG_RTW89_8852C=1 -DCONFIG_RTW89_8851B=1 -DCONFIG_RTW89_8852BT=1 -DCONFIG_RTW89_8922A=1 -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
