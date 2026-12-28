# lkpi_snd_hda.kur: Intel HDA de Linux (sound/hda core + common + codec generico + controlador
# snd-hda-intel) sobre lkpi_snd.kur. Los codecs de fabricante van en lkpi_snd_hda_codecs.kur.
LKPI_SND_HDA := $(LKPI_LINUX)/sound/hda
LKPI_DRV_SRCDIR := $(LKPI_SND_HDA)
LKPI_DRV_SRCS   := core/hda_bus_type.c core/bus.c core/device.c core/sysfs.c core/regmap.c \
                   core/controller.c core/stream.c core/array.c core/hdmi_chmap.c core/component.c \
                   core/i915.c \
                   common/bind.c common/codec.c common/jack.c common/auto_parser.c common/sysfs.c \
                   common/controller.c common/hwdep.c \
                   codecs/generic.c controllers/intel.c
LKPI_DRV_LOCAL_SRCS :=
include kernel/linuxkpi/drivers/lkpi_snd_cflags.mk
$(eval $(call LKPI_SND_MULTIINIT,lkpi_snd_hda,hda_bus_type generic intel))
LKPI_DRV_CFLAGS := $(LKPI_SND_CFLAGS) -I$(LKPI_SND_HDA)/common -I$(LKPI_SND_HDA)/core \
                   -I$(LKPI_SND_HDA)/controllers -I$(LKPI_SND_HDA)/codecs
LKPI_DRV_INSTALL := linuxkpi
