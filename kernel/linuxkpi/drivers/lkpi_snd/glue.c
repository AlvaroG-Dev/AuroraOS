// SPDX-License-Identifier: GPL-2.0-only
/*
 * lkpi_snd.kur: punto de entrada unico. Cada fichero de sound/core trae su
 * initcall (renombrado por el descriptor lkpi_snd.mk); aqui se encadenan en
 * el orden de Linux: sound (major 116) -> timer -> pcm -> hwdep.
 */
#include <linux/module.h>
#include <linux/init.h>

int lkpi_snd_sound_core_init(void);
void lkpi_snd_sound_core_exit(void);
int lkpi_snd_sound_init(void);
void lkpi_snd_sound_exit(void);
int lkpi_snd_timer_init(void);
void lkpi_snd_timer_exit(void);
int lkpi_snd_pcm_init(void);
void lkpi_snd_pcm_exit(void);
int lkpi_snd_hwdep_init(void);
void lkpi_snd_hwdep_exit(void);
int lkpi_snd_rawmidi_init(void);
void lkpi_snd_rawmidi_exit(void);

static int __init lkpi_snd_init(void)
{
	int ret = lkpi_snd_sound_core_init();

	if (ret)
		return ret;
	ret = lkpi_snd_sound_init();
	if (ret)
		goto err_core;
	ret = lkpi_snd_timer_init();
	if (ret)
		goto err_sound;
	ret = lkpi_snd_pcm_init();
	if (ret)
		goto err_timer;
	ret = lkpi_snd_hwdep_init();
	if (ret)
		goto err_pcm;
	ret = lkpi_snd_rawmidi_init();
	if (ret)
		goto err_hwdep;
	return 0;
err_hwdep:
	lkpi_snd_hwdep_exit();
err_pcm:
	lkpi_snd_pcm_exit();
err_timer:
	lkpi_snd_timer_exit();
err_sound:
	lkpi_snd_sound_exit();
err_core:
	lkpi_snd_sound_core_exit();
	return ret;
}

static void __exit lkpi_snd_exit(void)
{
	lkpi_snd_rawmidi_exit();
	lkpi_snd_hwdep_exit();
	lkpi_snd_pcm_exit();
	lkpi_snd_timer_exit();
	lkpi_snd_sound_exit();
	lkpi_snd_sound_core_exit();
}

module_init(lkpi_snd_init);
module_exit(lkpi_snd_exit);
MODULE_DESCRIPTION("Nucleo ALSA de Linux sobre LinuxKPI");
MODULE_LICENSE("GPL");
