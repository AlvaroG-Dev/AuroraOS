/* Envoltorio de mt76.h: su struct mt76_tx_cb tiene un campo `jiffies`, que aqui
 * es una macro. Se renombra solo dentro de esta cabecera (tx.c via sed). */
#ifndef _LKPI_MT76_WRAP_H
#define _LKPI_MT76_WRAP_H
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/io.h>
#include <linux/spinlock.h>
#include <linux/skbuff.h>
#include <linux/leds.h>
#include <linux/usb.h>
#include <linux/average.h>
#include <linux/soc/airoha/airoha_offload.h>
#include <linux/soc/mediatek/mtk_wed.h>
#include <net/mac80211.h>
#include <net/page_pool/helpers.h>
#pragma push_macro("jiffies")
#undef jiffies
#define jiffies mt76_cb_jiffies
#include <mt76.h>
#undef jiffies
#pragma pop_macro("jiffies")
#endif
