// mt7921e: lo que Linux compila solo con CONFIG_PM / CONFIG_MAC80211_DEBUGFS.
// Sin suspension ni debugfs en AuroraOS (S3 real es de Plan_Power.md).
#include <linux/types.h>
#include <linux/module.h>
struct mt76_dev;
struct mt792x_dev;

int mt76_connac_mcu_set_hif_suspend(struct mt76_dev *dev, bool suspend, bool wait_resp)
{
	return 0;
}
EXPORT_SYMBOL_GPL(mt76_connac_mcu_set_hif_suspend);

int mt7921_init_debugfs(struct mt792x_dev *dev)
{
	return 0;
}
EXPORT_SYMBOL_GPL(mt7921_init_debugfs);
