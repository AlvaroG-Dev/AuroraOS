/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Tablas de pines de los chipsets de Intel: los drivers/pinctrl/intel/pinctrl-<plataforma>.c de
 * Linux tal cual, sin su driver (amps_gpio.c solo necesita saber en que registro esta cada GPIO).
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#undef module_platform_driver
#undef subsys_initcall
#undef MODULE_LICENSE
#undef MODULE_AUTHOR
#undef MODULE_DESCRIPTION
#undef MODULE_IMPORT_NS
#undef MODULE_ALIAS
#define module_platform_driver(d) extern int lkpi_unused_decl
#define subsys_initcall(f) extern int lkpi_unused_decl
#define module_exit(f) extern int lkpi_unused_decl
#define MODULE_LICENSE(x)
#define MODULE_AUTHOR(x)
#define MODULE_DESCRIPTION(x)
#define MODULE_IMPORT_NS(x)
#define MODULE_ALIAS(x)
#pragma GCC diagnostic ignored "-Wunused-function"
#include "pinctrl-sunrisepoint.c"
#include "pinctrl-cannonlake.c"
#include "pinctrl-icelake.c"
#include "pinctrl-jasperlake.c"
#include "pinctrl-tigerlake.c"
#include "pinctrl-alderlake.c"
#include "pinctrl-meteorlake.c"
#include "pinctrl-meteorpoint.c"
#include "pinctrl-lakefield.c"
#include "pinctrl-elkhartlake.c"
#include "pinctrl-broxton.c"
#include "pinctrl-geminilake.c"
#include "pinctrl-lewisburg.c"
#include "pinctrl-emmitsburg.c"
#include "amps.h"

static const struct platform_driver *const drivers[] = {
	&spt_pinctrl_driver, &cnl_pinctrl_driver, &icl_pinctrl_driver, &jsl_pinctrl_driver,
	&tgl_pinctrl_driver, &adl_pinctrl_driver, &mtl_pinctrl_driver, &mtp_pinctrl_driver,
	&lkf_pinctrl_driver, &ehl_pinctrl_driver, &bxt_pinctrl_driver, &glk_pinctrl_driver,
	&lbg_pinctrl_driver, &ebg_pinctrl_driver,
};

/* Solo se comparan sus direcciones: distinguen que hay en driver_data. */
int intel_pinctrl_probe_by_hid(struct platform_device *pdev) { return -ENODEV; }
int intel_pinctrl_probe_by_uid(struct platform_device *pdev) { return -ENODEV; }
const struct dev_pm_ops intel_pinctrl_pm_ops;

const struct intel_pinctrl_soc_data *amps_intel_soc(const char *hid, const char *uid)
{
	const struct acpi_device_id *id;
	int i, j;

	for (i = 0; i < ARRAY_SIZE(drivers); i++) {
		for (id = drivers[i]->driver.acpi_match_table; id && id->id[0]; id++) {
			const struct intel_pinctrl_soc_data *const *t;

			if (strcmp((const char *)id->id, hid))
				continue;
			if (drivers[i]->probe == intel_pinctrl_probe_by_hid)
				return (const void *)id->driver_data;
			t = (const void *)id->driver_data;
			for (j = 0; t[j]; j++)
				if (t[j]->uid && !strcmp(t[j]->uid, uid))
					return t[j];
			return NULL;
		}
	}
	return NULL;
}
