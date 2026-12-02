#pragma once
/* Sin WED de MediaTek (solo SoC de router): stubs de la parte que mt76.h usa. */
#include <linux/types.h>
#include <linux/skbuff.h>
#include <linux/netdevice.h>
#include <linux/errno.h>
struct mtk_wed_device {
	bool active;
	void *dev;
	int wdma_idx;
};
static inline bool mtk_wed_device_active(struct mtk_wed_device *d) { return false; }
static inline bool mtk_wed_device_enabled(struct mtk_wed_device *d) { return false; }
enum { WED_WO_STA_REC = 0 };
static inline int mtk_wed_device_update_msg(struct mtk_wed_device *d, int id, void *d2, int len) { return -ENODEV; }
static inline int mtk_wed_device_setup_tc(struct mtk_wed_device *d, struct net_device *nd, int type, void *data) { return -EOPNOTSUPP; }
static inline bool mtk_wed_get_rx_capa(struct mtk_wed_device *d) { return false; }
static inline void mtk_wed_device_detach(struct mtk_wed_device *d) { }
static inline void mtk_wed_device_irq_set_mask(struct mtk_wed_device *d, u32 m) { }
