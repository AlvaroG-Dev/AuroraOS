// mt7915e: sin debugfs en AuroraOS.
struct mt7915_phy;

int mt7915_init_debugfs(struct mt7915_phy *phy)
{
	return 0;
}

struct mt7915_dev;
struct mt76_dev;

void mt7915_debugfs_rx_fw_monitor(struct mt7915_dev *dev, const void *data, int len)
{
}

_Bool mt7915_debugfs_rx_log(struct mt7915_dev *dev, const void *data, int len)
{
	return 0;
}

/* sin WED (offload de MediaTek SoC) */
void mt76_wed_dma_reset(struct mt76_dev *dev)
{
}
