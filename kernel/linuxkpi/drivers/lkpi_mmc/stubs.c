// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lo que el nucleo MMC saca de GPIO y reguladores (slot-gpio.c, regulator.c, pwrseq): en Aurora la
 * tarjeta la detecta el propio controlador (rtsx, sdhci...) y no hay reguladores ni GPIO que mirar.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/workqueue.h>
#include <linux/mmc/host.h>
#include <linux/mmc/slot-gpio.h>

int mmc_gpio_alloc(struct mmc_host *host) { return 0; }

int mmc_gpiod_request_cd(struct mmc_host *host, const char *con_id, unsigned int idx, bool override_active_level,
			 unsigned int debounce)
{
	return -ENOENT;
}
EXPORT_SYMBOL(mmc_gpiod_request_cd);

int mmc_gpiod_request_ro(struct mmc_host *host, const char *con_id, unsigned int idx, unsigned int debounce)
{
	return -ENOENT;
}
EXPORT_SYMBOL(mmc_gpiod_request_ro);

int mmc_gpio_set_cd_wake(struct mmc_host *host, bool on) { return 0; }
EXPORT_SYMBOL(mmc_gpio_set_cd_wake);

void mmc_gpiod_request_cd_irq(struct mmc_host *host) { }
EXPORT_SYMBOL(mmc_gpiod_request_cd_irq);

void mmc_regulator_register_undervoltage_notifier(struct mmc_host *host) { }
void mmc_regulator_unregister_undervoltage_notifier(struct mmc_host *host) { }
void mmc_undervoltage_workfn(struct work_struct *work) { }

int mmc_gpio_get_cd(struct mmc_host *host) { return -ENOSYS; }
EXPORT_SYMBOL(mmc_gpio_get_cd);
int mmc_gpio_get_ro(struct mmc_host *host) { return -ENOSYS; }
EXPORT_SYMBOL(mmc_gpio_get_ro);
bool mmc_host_can_gpio_cd(struct mmc_host *host) { return false; }
EXPORT_SYMBOL(mmc_host_can_gpio_cd);
bool mmc_host_can_gpio_ro(struct mmc_host *host) { return false; }
EXPORT_SYMBOL(mmc_host_can_gpio_ro);
int mmc_regulator_get_supply(struct mmc_host *mmc) { return 0; }
EXPORT_SYMBOL(mmc_regulator_get_supply);
