/* mt7915.h tiene un campo `jiffies` (struct mt7915_sta), que aqui es una macro: se renombra
 * dentro de la cabecera y de mac.c/main.c (LKPI_DRV_SEDEXPR). */
#ifndef _LKPI_MT7915_WRAP_H
#define _LKPI_MT7915_WRAP_H
#include "../lkpi_mt7921e/lkpi_mt76_wrap.h"
#include <linux/thermal.h>
#include <linux/hwmon.h>
#include <linux/hwmon-sysfs.h>
#include <mt76_connac.h>
#include <mt76_connac_mcu.h>
#include <mt76_connac2_mac.h>
#pragma push_macro("jiffies")
#undef jiffies
#define jiffies mt76_sta_jiffies
#include <mt7915.h>
#undef jiffies
#pragma pop_macro("jiffies")
#endif
