// SPDX-License-Identifier: GPL-2.0-only
/*
 * Reloj monotono (ktime) y esperas (ndelay, msleep, usleep_range), sobre el
 * reloj de ns del nucleo de Aurora (kernel/ktime.c): el mismo que ven los
 * programas en CLOCK_MONOTONIC.
 */
#include <linux/kernel.h>
#include <linux/export.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/sched.h>

#include "../aurora.h"
#include "../lkpi_internal.h"

u64 lkpi_ktime_get_ns(void)
{
	return aurora_ktime_ns();
}
EXPORT_SYMBOL(lkpi_ktime_get_ns);

u64 lkpi_ktime_get_real_ns(void)
{
	return aurora_ktime_real_ns();
}
EXPORT_SYMBOL(lkpi_ktime_get_real_ns);

void lkpi_time_init(void)
{
	if (!aurora_ktime_hres())
		pr_warn("linuxkpi: TSC sin calibrar, ktime con la resolucion del tick\n");
}

/* ------------------------------------------------------------ esperas */

void lkpi_ndelay(unsigned long nsecs)
{
	/* Sin TSC el reloj va a saltos: un tick de mas, que ya esta empezado. */
	u64 end = aurora_ktime_ns() + nsecs + (aurora_ktime_hres() ? 0 : NSEC_PER_MSEC);

	while (aurora_ktime_ns() < end)
		cpu_relax();
}
EXPORT_SYMBOL(lkpi_ndelay);

/* Duerme en `state` hasta que pasen al menos `j` jiffies. */
static long lkpi_sleep_jiffies(unsigned long j, unsigned int state)
{
	unsigned long end = jiffies + j;
	long left = (long)j;

	while (left > 0) {
		__set_current_state(state);
		schedule_timeout(left);
		left = (long)(end - jiffies);
		if ((state & TASK_INTERRUPTIBLE) && signal_pending(current))
			break;
	}
	return left > 0 ? left : 0;
}

void lkpi_msleep(unsigned int msecs)
{
	/* +1: el tick en curso ya esta empezado. */
	lkpi_sleep_jiffies(msecs_to_jiffies(msecs) + 1, TASK_UNINTERRUPTIBLE);
}
EXPORT_SYMBOL(lkpi_msleep);

unsigned long lkpi_msleep_interruptible(unsigned int msecs)
{
	return jiffies_to_msecs(lkpi_sleep_jiffies(msecs_to_jiffies(msecs) + 1,
						   TASK_INTERRUPTIBLE));
}
EXPORT_SYMBOL(lkpi_msleep_interruptible);

void lkpi_usleep_range_state(unsigned long min, unsigned long max, unsigned int state)
{
	u64 end = aurora_ktime_ns() + (u64)min * NSEC_PER_USEC;

	(void)max;
	if (min < LKPI_USLEEP_SPIN_US || !aurora_ktime_hres()) {
		if (min < 1000) {
			lkpi_ndelay(min * NSEC_PER_USEC);
			return;
		}
		lkpi_sleep_jiffies(usecs_to_jiffies(min) + 1, state);
		return;
	}
	while (aurora_ktime_ns() < end) {
		__set_current_state(state);
		lkpi_schedule_until_ns(end);
		if ((state & TASK_INTERRUPTIBLE) && signal_pending(current))
			break;
	}
}
EXPORT_SYMBOL(lkpi_usleep_range_state);
