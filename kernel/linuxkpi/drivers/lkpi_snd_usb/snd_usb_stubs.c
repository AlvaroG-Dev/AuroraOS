// SPDX-License-Identifier: GPL-2.0-only
/* snd-usb-audio sin procfs (proc.c) ni cambio de configuracion por quirk. */
#include <linux/usb.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include "usbaudio.h"
#include "card.h"
struct snd_usb_stream;
#include "proc.h"

void snd_usb_audio_create_proc(struct snd_usb_audio *chip) { }
void snd_usb_proc_pcm_format_add(struct snd_usb_stream *stream) { }
int usb_driver_set_configuration(struct usb_device *udev, int config)
{
	return -EOPNOTSUPP;
}
