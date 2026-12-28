# lkpi_snd_hda.kur: Intel HDA de Linux sobre lkpi_snd.kur: core + common + codec generico + codecs
# de fabricante (Realtek ALC2xx/6xx/8xx, HDMI/DP de Intel, AMD y NVIDIA, Conexant, IDT/Sigmatel, VIA,
# Analog Devices, CMedia, Creative CA0110 y CA0132 (con su DSP), Cirrus CS420x/421x/8409, Si3054,
# Senary) + controlador snd-hda-intel.
# Todo en un solo modulo: los drivers de codec se registran ANTES que el controlador, que al sondear
# el bus enlaza cada codec con su driver (en Linux lo hace request_module; aqui no hay udev).
LKPI_SND_HDA := $(LKPI_LINUX)/sound/hda
LKPI_DRV_SRCDIR := $(LKPI_SND_HDA)
LKPI_SND_RTK := alc260 alc262 alc268 alc269 alc662 alc680 alc861 alc861vd alc880 alc882
LKPI_SND_HDMI := hdmi intelhdmi atihdmi nvhdmi nvhdmi-mcp simplehdmi
LKPI_SND_OTHER := analog ca0110 ca0132 cmedia cm9825 conexant sigmatel via si3054 senarytech
LKPI_DRV_SRCS   := core/hda_bus_type.c core/bus.c core/device.c core/sysfs.c core/regmap.c \
                   core/controller.c core/stream.c core/array.c core/hdmi_chmap.c core/component.c \
                   core/i915.c \
                   common/bind.c common/codec.c common/jack.c common/auto_parser.c common/sysfs.c \
                   common/controller.c common/hwdep.c common/proc.c \
                   codecs/generic.c \
                   codecs/realtek/realtek.c $(addprefix codecs/realtek/,$(addsuffix .c,$(LKPI_SND_RTK))) \
                   codecs/hdmi/eld.c $(addprefix codecs/hdmi/,$(addsuffix .c,$(LKPI_SND_HDMI))) \
                   $(addprefix codecs/,$(addsuffix .c,$(LKPI_SND_OTHER))) \
                   codecs/cirrus/cs420x.c codecs/cirrus/cs421x.c codecs/cirrus/cs8409.c \
                   codecs/cirrus/cs8409-tables.c codecs/side-codecs/hda_component.c \
                   controllers/intel.c
LKPI_DRV_LOCAL_SRCS :=
include kernel/linuxkpi/drivers/lkpi_snd_cflags.mk
# el generico hdmi.c va primero: los otros HDMI lo usan como biblioteca; el controlador, el ultimo
$(eval $(call LKPI_SND_MULTIINIT,lkpi_snd_hda,hda_bus_type generic $(LKPI_SND_HDMI) $(LKPI_SND_RTK) $(LKPI_SND_OTHER) cs420x cs421x cs8409 intel))
# cada codec es un driver HDA con su nombre (KBUILD_MODNAME)
$(foreach b,$(LKPI_SND_HDMI) $(LKPI_SND_RTK) $(LKPI_SND_OTHER) cs420x cs421x cs8409,$(eval LKPI_DRV_CFLAGS_$(b).c += -UKBUILD_MODNAME '-DKBUILD_MODNAME="snd_hda_codec_$(subst -,_,$(b))"'))
LKPI_DRV_CFLAGS := $(LKPI_SND_CFLAGS) -I$(LKPI_SND_HDA)/common -I$(LKPI_SND_HDA)/core \
                   -I$(LKPI_SND_HDA)/controllers -I$(LKPI_SND_HDA)/codecs \
                   -I$(LKPI_SND_HDA)/codecs/realtek -I$(LKPI_SND_HDA)/codecs/hdmi \
                   -I$(LKPI_SND_HDA)/codecs/cirrus -I$(LKPI_SND_HDA)/codecs/side-codecs
LKPI_DRV_INSTALL := linuxkpi
