# lkpi_snd_usb.kur: USB Audio Class de Linux (snd-usb-audio + snd-usbmidi-lib): auriculares, altavoces,
# microfonos y DACs USB. Sobre lkpi_snd.kur y lkpi_usbcore.kur. Sin procfs, sin media controller, sin MIDI 2.
include kernel/linuxkpi/drivers/lkpi_snd_cflags.mk
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/sound/usb
LKPI_DRV_SRCS   := card.c clock.c endpoint.c fcp.c format.c helper.c implicit.c mixer.c mixer_quirks.c \
                   mixer_scarlett.c mixer_scarlett2.c mixer_us16x08.c mixer_s1810c.c pcm.c \
                   quirks.c stream.c validate.c midi.c proc.c
LKPI_DRV_LOCAL_SRCS := kernel/linuxkpi/drivers/lkpi_snd_usb/snd_usb_power.c kernel/linuxkpi/drivers/lkpi_snd_usb/snd_usb_stubs.c
$(eval $(call LKPI_SND_MULTIINIT,lkpi_snd_usb,card))
LKPI_DRV_CFLAGS := $(LKPI_SND_CFLAGS) -include linux/usb.h -UCONFIG_PM -UCONFIG_PM_SLEEP -DCONFIG_SND_USB=1 -DCONFIG_SND_USB_AUDIO=1 \
                   -DCONFIG_SND_RAWMIDI=1 -DCONFIG_SND_RAWMIDI_SEQ=0 -DCONFIG_SND_USB_AUDIO_MODULE=1 -I$(LKPI_LINUX)/sound/usb -idirafter $(LKPI_LINUX)/include/uapi
LKPI_DRV_INSTALL := linuxkpi
