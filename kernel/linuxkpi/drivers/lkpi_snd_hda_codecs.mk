# lkpi_snd_hda_codecs.kur: codecs HDA de Linux (Realtek ALC2xx/6xx/8xx, HDMI/DP de Intel, AMD y
# NVIDIA, Conexant, IDT/Sigmatel, VIA, Analog Devices, CMedia, Creative CA0110, Cirrus CS420x/421x,
# Silicon Labs Si3054, Senary) sobre lkpi_snd_hda.kur. Sin CA0132 (DSP) ni los amplificadores I2C/SPI.
include kernel/linuxkpi/drivers/lkpi_snd_cflags.mk
LKPI_SND_HDA := $(LKPI_LINUX)/sound/hda
LKPI_DRV_SRCDIR := $(LKPI_SND_HDA)/codecs
LKPI_SND_RTK := alc260 alc262 alc268 alc269 alc662 alc680 alc861 alc861vd alc880 alc882
LKPI_SND_HDMI := hdmi intelhdmi atihdmi nvhdmi nvhdmi-mcp simplehdmi
LKPI_SND_OTHER := analog ca0110 cmedia cm9825 conexant sigmatel via si3054 senarytech
LKPI_DRV_SRCS   := realtek/realtek.c $(addprefix realtek/,$(addsuffix .c,$(LKPI_SND_RTK))) \
                   hdmi/eld.c $(addprefix hdmi/,$(addsuffix .c,$(LKPI_SND_HDMI))) \
                   $(addsuffix .c,$(LKPI_SND_OTHER)) cirrus/cs420x.c cirrus/cs421x.c side-codecs/hda_component.c
LKPI_DRV_LOCAL_SRCS :=
# el generico hdmi.c va primero: los otros HDMI lo usan como biblioteca
$(eval $(call LKPI_SND_MULTIINIT,lkpi_snd_hda_codecs,$(LKPI_SND_HDMI) $(LKPI_SND_RTK) $(LKPI_SND_OTHER) cs420x cs421x))
LKPI_DRV_CFLAGS := $(LKPI_SND_CFLAGS) -I$(LKPI_SND_HDA)/common -I$(LKPI_SND_HDA)/core -I$(LKPI_SND_HDA)/codecs \
                   -I$(LKPI_SND_HDA)/codecs/realtek -I$(LKPI_SND_HDA)/codecs/hdmi -I$(LKPI_SND_HDA)/codecs/cirrus -I$(LKPI_SND_HDA)/codecs/side-codecs
LKPI_DRV_INSTALL := linuxkpi
