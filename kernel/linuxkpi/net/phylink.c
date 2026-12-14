// SPDX-License-Identifier: GPL-2.0-only
/*
 * phylink minimo sobre el mini phylib de phy.c (Plan_Red.md): un MAC con un
 * PHY MDIO (asix ax88772, smsc95xx...). Sin SFP, PCS, fixed-link ni in-band:
 * el estado del enlace sale del phy_device (sondeo de phy.c) y se traduce a
 * mac_link_up()/mac_link_down() del MAC, y a la portadora del netdev.
 */
#include <linux/kernel.h>
#include <linux/export.h>
#include <linux/netdevice.h>
#include <linux/phylink.h>
#include <linux/ethtool.h>
#include <linux/slab.h>

#define LKPI_MAX_PHYLINK 8

struct phylink {
	struct phylink_config *config;
	const struct phylink_mac_ops *mac_ops;
	struct net_device *ndev;
	struct phy_device *phydev;
	phy_interface_t iface;
	bool link_up;
	bool started;
	bool tx_pause, rx_pause, autoneg_pause;
};

static struct phylink *lkpi_phylinks[LKPI_MAX_PHYLINK];

static struct phylink *pl_for(struct net_device *dev)
{
	int i;

	for (i = 0; i < LKPI_MAX_PHYLINK; i++)
		if (lkpi_phylinks[i] && lkpi_phylinks[i]->ndev == dev)
			return lkpi_phylinks[i];
	return NULL;
}

static void phylink_adjust(struct net_device *dev)
{
	struct phylink *pl = pl_for(dev);
	struct phy_device *p;

	if (!pl || !pl->started || !(p = pl->phydev))
		return;
	if (p->link && !pl->link_up) {
		struct phylink_link_state st = {};
		bool tx = pl->tx_pause, rx = pl->rx_pause;

		st.interface = pl->iface;
		st.speed = p->speed;
		st.duplex = p->duplex;
		st.link = 1;
		st.an_complete = 1;
		linkmode_copy(st.advertising, p->advertising);
		linkmode_copy(st.lp_advertising, p->lp_advertising);
		if (pl->autoneg_pause) {
			tx = p->pause || p->asym_pause;
			rx = p->pause;
		}
		if (pl->mac_ops->mac_config)
			pl->mac_ops->mac_config(pl->config, MLO_AN_PHY, &st);
		pl->mac_ops->mac_link_up(pl->config, p, MLO_AN_PHY, pl->iface,
					 p->speed, p->duplex, tx, rx);
		pl->link_up = true;
		netif_carrier_on(dev);
	} else if (!p->link && pl->link_up) {
		pl->mac_ops->mac_link_down(pl->config, MLO_AN_PHY, pl->iface);
		pl->link_up = false;
		netif_carrier_off(dev);
	}
}

struct phylink *phylink_create(struct phylink_config *config, const struct fwnode_handle *fwnode,
			       phy_interface_t iface, const struct phylink_mac_ops *mac_ops)
{
	struct phylink *pl = kzalloc(sizeof(*pl), GFP_KERNEL);
	int i;

	if (!pl)
		return ERR_PTR(-ENOMEM);
	pl->config = config;
	pl->mac_ops = mac_ops;
	pl->iface = iface;
	pl->autoneg_pause = true;
	pl->ndev = to_net_dev(config->dev);
	for (i = 0; i < LKPI_MAX_PHYLINK; i++)
		if (!lkpi_phylinks[i]) {
			lkpi_phylinks[i] = pl;
			return pl;
		}
	kfree(pl);
	return ERR_PTR(-ENOSPC);
}
EXPORT_SYMBOL(phylink_create);

void phylink_destroy(struct phylink *pl)
{
	int i;

	if (!pl)
		return;
	for (i = 0; i < LKPI_MAX_PHYLINK; i++)
		if (lkpi_phylinks[i] == pl)
			lkpi_phylinks[i] = NULL;
	kfree(pl);
}
EXPORT_SYMBOL(phylink_destroy);

int phylink_connect_phy(struct phylink *pl, struct phy_device *phy)
{
	int ret = phy_connect_direct(pl->ndev, phy, phylink_adjust, pl->iface);

	if (ret)
		return ret;
	pl->phydev = phy;
	return 0;
}
EXPORT_SYMBOL(phylink_connect_phy);

void phylink_disconnect_phy(struct phylink *pl)
{
	if (pl->phydev) {
		phy_disconnect(pl->phydev);
		pl->phydev = NULL;
	}
	if (pl->link_up) {
		pl->mac_ops->mac_link_down(pl->config, MLO_AN_PHY, pl->iface);
		pl->link_up = false;
	}
}
EXPORT_SYMBOL(phylink_disconnect_phy);

void phylink_start(struct phylink *pl)
{
	pl->started = true;
	if (pl->phydev)
		phy_start(pl->phydev);
}
EXPORT_SYMBOL(phylink_start);

void phylink_stop(struct phylink *pl)
{
	if (pl->phydev)
		phy_stop(pl->phydev);
	pl->started = false;
	if (pl->link_up) {
		pl->mac_ops->mac_link_down(pl->config, MLO_AN_PHY, pl->iface);
		pl->link_up = false;
		netif_carrier_off(pl->ndev);
	}
}
EXPORT_SYMBOL(phylink_stop);

void phylink_suspend(struct phylink *pl, bool mac_wol)
{
	phylink_stop(pl);
	if (pl->phydev && !mac_wol)
		phy_suspend(pl->phydev);
}
EXPORT_SYMBOL(phylink_suspend);

void phylink_resume(struct phylink *pl)
{
	if (pl->phydev)
		phy_resume(pl->phydev);
	phylink_start(pl);
}
EXPORT_SYMBOL(phylink_resume);

void phylink_ethtool_get_pauseparam(struct phylink *pl, struct ethtool_pauseparam *pause)
{
	pause->autoneg = pl->autoneg_pause;
	pause->tx_pause = pl->tx_pause;
	pause->rx_pause = pl->rx_pause;
}
EXPORT_SYMBOL(phylink_ethtool_get_pauseparam);

int phylink_ethtool_set_pauseparam(struct phylink *pl, struct ethtool_pauseparam *pause)
{
	pl->autoneg_pause = pause->autoneg;
	pl->tx_pause = pause->tx_pause;
	pl->rx_pause = pause->rx_pause;
	if (pl->phydev) {
		phy_set_asym_pause(pl->phydev, pause->rx_pause, pause->tx_pause);
		return phy_start_aneg(pl->phydev);
	}
	return 0;
}
EXPORT_SYMBOL(phylink_ethtool_set_pauseparam);

int phylink_ethtool_ksettings_get(struct phylink *pl, struct ethtool_link_ksettings *cmd)
{
	if (!pl->phydev)
		return -EOPNOTSUPP;
	phy_ethtool_ksettings_get(pl->phydev, cmd);
	return 0;
}
EXPORT_SYMBOL(phylink_ethtool_ksettings_get);

int phylink_ethtool_ksettings_set(struct phylink *pl, const struct ethtool_link_ksettings *cmd)
{
	if (!pl->phydev)
		return -EOPNOTSUPP;
	return phy_ethtool_ksettings_set(pl->phydev, cmd);
}
EXPORT_SYMBOL(phylink_ethtool_ksettings_set);

int phylink_ethtool_nway_reset(struct phylink *pl)
{
	return pl->phydev ? phy_start_aneg(pl->phydev) : -EOPNOTSUPP;
}
EXPORT_SYMBOL(phylink_ethtool_nway_reset);

int phylink_mii_ioctl(struct phylink *pl, struct ifreq *ifr, int cmd)
{
	return pl->phydev ? phy_mii_ioctl(pl->phydev, ifr, cmd) : -EOPNOTSUPP;
}
EXPORT_SYMBOL(phylink_mii_ioctl);
