# ath10k.kur: Atheros QCA988x/QCA6174/QCA9377/QCA99x0 (802.11ac PCIe) = ath (comun) + ath10k core + ce + pci en un modulo.
# Sin debugfs, WoW, thermal, spectral ni coredump.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/drivers/net/wireless/ath
LKPI_DRV_SRCS   := \
  ath10k/mac.c ath10k/debug.c ath10k/core.c ath10k/htc.c ath10k/htt.c ath10k/htt_rx.c ath10k/htt_tx.c ath10k/txrx.c \
  ath10k/wmi.c ath10k/wmi-tlv.c ath10k/bmi.c ath10k/hw.c ath10k/p2p.c ath10k/swap.c ath10k/ce.c ath10k/pci.c
LKPI_DRV_LOCAL_SRCS :=
LKPI_DRV_CFLAGS := -I$(LKPI_LINUX)/drivers/net/wireless/ath -I$(LKPI_LINUX)/drivers/net/wireless/ath/ath10k \
  -include linux/hrtimer.h -include linux/netdevice.h -include linux/leds.h -include linux/pci.h -include linux/in.h -include linux/of.h -include linux/idr.h \
  -DCONFIG_CFG80211=1 -DCONFIG_MAC80211=1 -DCONFIG_ATH10K_PCI=1 -DCONFIG_ATH10K_CE=1 -Wno-override-init
LKPI_DRV_INSTALL := linuxkpi
