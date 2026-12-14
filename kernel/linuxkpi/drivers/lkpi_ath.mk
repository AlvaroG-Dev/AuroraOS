# ath.kur: parte comun de los drivers Atheros (regd, claves, DFS), compartida por ath9k y ath10k.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/wireless/ath
LKPI_DRV_SRCS   := main.c regd.c hw.c key.c dfs_pattern_detector.c dfs_pri_detector.c
LKPI_DRV_LOCAL_SRCS := kernel/linuxkpi/drivers/lkpi_empty_init.c
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/wireless/ath \
  -include linux/hrtimer.h -include linux/netdevice.h -include linux/leds.h -include linux/pci.h -include linux/in.h -include linux/of.h \
  -DCONFIG_CFG80211=1 -DCONFIG_MAC80211=1 -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
