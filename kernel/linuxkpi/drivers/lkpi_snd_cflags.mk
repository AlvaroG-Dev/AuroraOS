# Opciones comunes de los modulos de sonido de Linux sobre LinuxKPI (ver lkpi_snd.mk).
LKPI_SND_CFLAGS := -include kernel/linuxkpi/drivers/lkpi_snd/snd_prelude.h -include linux/hrtimer.h \
                   -DCONFIG_SND=1 -DCONFIG_SND_PCM=1 -DCONFIG_SND_TIMER=1 -DCONFIG_SND_JACK=1 \
                   -DCONFIG_SND_HWDEP=1 -DCONFIG_HAS_DMA=1 -DCONFIG_SND_MAJOR=116 \
                   -DCONFIG_SND_HDA=1 -DCONFIG_SND_HDA_CORE=1 -DCONFIG_SND_HDA_INTEL=1 \
                   -DCONFIG_SND_HDA_HWDEP=1 -DCONFIG_SND_HDA_GENERIC=1 -DCONFIG_SND_HDA_COMPONENT=1 \
                   -DCONFIG_SND_HDA_DSP_LOADER=1 -DCONFIG_SND_HDA_CODEC_CA0132_DSP=1 -DCONFIG_SND_HDA_I915=1 -DCONFIG_SND_HDA_GENERIC_LEDS=1 -DCONFIG_SND_HDA_PREALLOC_SIZE=2048 \
                   -DCONFIG_SND_HDA_POWER_SAVE_DEFAULT=0 \
                   -DCONFIG_PM=1 -DCONFIG_PM_SLEEP=1 -DCONFIG_PCI=1 \
                   -DCONFIG_SND_PROC_FS=1 -DCONFIG_SND_VERBOSE_PROCFS=1 -DLKPI_REAL_PROC=1 -DLKPI_ACPI_DEV=1

# Varios ficheros de Linux con su propio module_init (un .kur solo tiene un kur_init): cada
# initcall se renombra a lkpi_mi_<base>_init y un glue generado los encadena en orden.
#   $(call LKPI_SND_MULTIINIT,<modulo>,<base1> <base2> ...)   (nombre del fichero sin .c)
# Pone LKPI_DRV_CFLAGS_<base>.c y anade el glue a LKPI_DRV_LOCAL_SRCS.
define LKPI_SND_MI_FLAGS
LKPI_DRV_CFLAGS_$(1).c += '-Dmodule_init(f)=int lkpi_mi_$(subst -,_,$(1))_init(void) { return f(); }' \
        '-Dsubsys_initcall(f)=int lkpi_mi_$(subst -,_,$(1))_init(void) { return f(); }' \
        '-Dmodule_exit(f)=void lkpi_mi_$(subst -,_,$(1))_exit(void) { f(); }'
endef
define LKPI_SND_MULTIINIT
$(shell mkdir -p build/linuxkpi/glue && rm -f build/linuxkpi/glue/$(1)_glue.c)
$(foreach b,$(2),$(eval $(call LKPI_SND_MI_FLAGS,$(b))))
$(file >>build/linuxkpi/glue/$(1)_glue.c,// Generado por lkpi_snd_cflags.mk: encadena los initcall de $(1).)
$(file >>build/linuxkpi/glue/$(1)_glue.c,#include <linux/module.h>)
$(file >>build/linuxkpi/glue/$(1)_glue.c,#include <linux/init.h>)
$(foreach b,$(2),$(file >>build/linuxkpi/glue/$(1)_glue.c,int lkpi_mi_$(subst -,_,$(b))_init(void); void lkpi_mi_$(subst -,_,$(b))_exit(void);))
$(file >>build/linuxkpi/glue/$(1)_glue.c,static int __init mi_init(void) {)
$(file >>build/linuxkpi/glue/$(1)_glue.c,	int r, n = 0;)
$(foreach b,$(2),$(file >>build/linuxkpi/glue/$(1)_glue.c,	r = lkpi_mi_$(subst -,_,$(b))_init(); if (r) pr_warn("$(1): $(b) no inicia (%d)\n", r); else n++;))
$(file >>build/linuxkpi/glue/$(1)_glue.c,	return n ? 0 : -ENODEV;)
$(file >>build/linuxkpi/glue/$(1)_glue.c,})
$(file >>build/linuxkpi/glue/$(1)_glue.c,static void __exit mi_exit(void) {)
$(foreach b,$(call reverse,$(2)),$(file >>build/linuxkpi/glue/$(1)_glue.c,	lkpi_mi_$(subst -,_,$(b))_exit();))
$(file >>build/linuxkpi/glue/$(1)_glue.c,})
$(file >>build/linuxkpi/glue/$(1)_glue.c,module_init(mi_init);)
$(file >>build/linuxkpi/glue/$(1)_glue.c,module_exit(mi_exit);)
$(file >>build/linuxkpi/glue/$(1)_glue.c,MODULE_LICENSE("GPL");)
LKPI_DRV_LOCAL_SRCS += build/linuxkpi/glue/$(1)_glue.c
endef
reverse = $(if $(1),$(call reverse,$(wordlist 2,$(words $(1)),$(1)))) $(firstword $(1))
