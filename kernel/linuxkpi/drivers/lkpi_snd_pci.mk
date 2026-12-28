# lkpi_snd_pci.kur: soundcards PCI antiguas/virtualizadas de Linux: AC97 (codec + bus), Intel ICH
# (intel8x0, el AC97 de QEMU "-device AC97"), Ensoniq ES1370/ES1371 ("-device es1370"). Sobre lkpi_snd.kur.
LKPI_SND_ROOT := $(LKPI_LINUX)/sound
LKPI_DRV_SRCDIR := $(LKPI_SND_ROOT)
LKPI_DRV_SRCS   := ac97_bus.c pci/ac97/ac97_codec.c pci/ac97/ac97_pcm.c pci/ac97/ac97_proc.c \
                   pci/ak4531_codec.c pci/intel8x0.c pci/ens1370.c pci/ens1371.c
LKPI_DRV_LOCAL_SRCS :=
include kernel/linuxkpi/drivers/lkpi_snd_cflags.mk
$(eval $(call LKPI_SND_MULTIINIT,lkpi_snd_pci,ac97_bus intel8x0 ens1370 ens1371))
# cada tarjeta es un driver PCI con su nombre (KBUILD_MODNAME): sin esto chocan en el registro
$(foreach b,intel8x0 ens1370 ens1371,$(eval LKPI_DRV_CFLAGS_$(b).c += -UKBUILD_MODNAME '-DKBUILD_MODNAME="snd_$(b)"'))
LKPI_DRV_CFLAGS := $(LKPI_SND_CFLAGS) -DCONFIG_SND_AC97_CODEC=1 -DCONFIG_SND_AC97_POWER_SAVE_DEFAULT=0 \
                   -I$(LKPI_SND_ROOT)/pci/ac97 -I$(LKPI_SND_ROOT)/pci
LKPI_DRV_INSTALL := linuxkpi
