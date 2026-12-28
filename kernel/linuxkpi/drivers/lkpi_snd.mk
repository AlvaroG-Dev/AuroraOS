# lkpi_snd.kur: nucleo ALSA de Linux (sound/core: tarjetas, control, PCM, timer, hwdep, jack)
# sobre LinuxKPI. Crea /dev/snd/{controlC*,pcmC*D*{p,c},timer,hwC*}.
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/sound/core
LKPI_DRV_SRCS   := sound.c init.c memory.c control.c misc.c device.c vmaster.c ctljack.c jack.c \
                   pcm.c pcm_native.c pcm_lib.c pcm_misc.c pcm_memory.c memalloc.c pcm_timer.c \
                   pcm_drm_eld.c pcm_iec958.c timer.c hwdep.c rawmidi.c ../sound_core.c
LKPI_DRV_CFLAGS := -DCONFIG_PM=1 -DCONFIG_PM_SLEEP=1 -I$(LKPI_LINUX)/sound/core -include kernel/linuxkpi/drivers/lkpi_snd/snd_prelude.h -DCONFIG_SND=1 -DCONFIG_SND_PCM=1 \
                   -DCONFIG_SND_TIMER=1 -DCONFIG_SND_PCM_TIMER=1 -DCONFIG_SND_JACK=1 -DCONFIG_SND_VMASTER=1 \
                   -DCONFIG_SND_HWDEP=1 -DCONFIG_SND_RAWMIDI=1 -DCONFIG_SND_DYNAMIC_MINORS=1 \
                   -DCONFIG_SND_MAX_CARDS=8 -DCONFIG_HAS_DMA=1 -DCONFIG_X86=1 -DCONFIG_SND_MAJOR=116 -DCONFIG_SND_DEBUG=0 -DCONFIG_SND_PCM_ELD=1 -DCONFIG_SND_PCM_IEC958=1 \
                   -DCONFIG_SND_CTL_INPUT_VALIDATION=1 \
                   -DCONFIG_SND_SUPPORT_OLD_API=1
LKPI_DRV_LOCAL_SRCS := kernel/linuxkpi/drivers/lkpi_snd/glue.c kernel/linuxkpi/drivers/lkpi_snd/mixer_bridge.c
define SND_INITRENAME
LKPI_DRV_CFLAGS_$(1).c := '-Dsubsys_initcall(f)=int lkpi_snd_$(1)_init(void) { return f(); }' \
                          '-Dmodule_init(f)=int lkpi_snd_$(1)_init(void) { return f(); }' \
                          '-Dmodule_exit(f)=void lkpi_snd_$(1)_exit(void) { f(); }'
endef
$(foreach f,sound timer pcm hwdep rawmidi,$(eval $(call SND_INITRENAME,$(f))))
$(eval $(call SND_INITRENAME,sound_core))
LKPI_DRV_INSTALL := linuxkpi
