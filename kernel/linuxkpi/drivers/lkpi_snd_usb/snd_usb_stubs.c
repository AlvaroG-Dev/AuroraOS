// SPDX-License-Identifier: GPL-2.0-only
/* snd-usb-audio sin cambio de configuracion por quirk. */
#include <linux/usb.h>

int usb_driver_set_configuration(struct usb_device *udev, int config)
{
	return -EOPNOTSUPP;
}
