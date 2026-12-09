// SPDX-License-Identifier: GPL-2.0-only
/*
 * stmmac DCB Handling - the 802.1Qaz ETS default settings
 */

#include <linux/dcbnl.h>
#include <net/dcbnl.h>

#include "stmmac.h"

u8 stmmac_dcb_num_tc(const u8 *prio_tc)
{
	u8 max_prio = 0;
	int i;

	if (!stmmac_dcb_ets_configured(prio_tc))
		return 0;

	for (i = 0; i < IEEE_8021QAZ_MAX_TCS; i++)
		max_prio = max(max_prio, prio_tc[i]);

	return 1 + max_prio;
}

/* An unconfigured ETS layout marks every priority as unmapped */
void stmmac_dcb_invalidate_prio_tc(u8 *prio_tc)
{
	memset(prio_tc, 0xff, IEEE_8021QAZ_MAX_TCS);
}

/* The ETS layout is only usable once every priority maps to a TC */
bool stmmac_dcb_ets_configured(const u8 *prio_tc)
{
	int i;

	for (i = 0; i < IEEE_8021QAZ_MAX_TCS; i++)
		if (prio_tc[i] >= IEEE_8021QAZ_MAX_TCS)
			return false;

	return true;
}

/* Look up the priority mask for a TX queue; returns a negative value
 * when the ETS layout is not in use
 */
int stmmac_dcb_lookup_tx_prio(struct stmmac_priv *priv, unsigned int queue)
{
	const u8 *prio_tc = priv->dcbnl_settings.prio_tc;
	int prio = 0;
	int p;

	if (!stmmac_dcb_ets_configured(prio_tc))
		return -1;

	if (stmmac_dcb_num_tc(prio_tc) == 1) {
		/* single TC can span all queues */
		return 0xff;
	}

	for (p = 0; p < IEEE_8021QAZ_MAX_TCS; p++)
		if (prio_tc[p] == queue)
			prio |= BIT(p);

	return prio;
}

u32 stmmac_dcb_tc_ets_mask(struct stmmac_priv *priv)
{
	u8 num_tc = stmmac_dcb_num_tc(priv->dcbnl_settings.prio_tc);
	u32 mask = 0;
	int i;

	for (i = 0; i < num_tc; i++)
		if (priv->dcbnl_settings.tc_tsa[i] == IEEE_8021QAZ_TSA_ETS)
			mask |= BIT(i);

	return mask;
}

void stmmac_dcb_program_ets_weights(struct stmmac_priv *priv)
{
	u8 num_tc = stmmac_dcb_num_tc(priv->dcbnl_settings.prio_tc);
	int i;

	for (i = 0; i < num_tc; i++) {
		u8 bw = priv->dcbnl_settings.tc_tx_bw[i];

		if (priv->dcbnl_settings.tc_tsa[i] != IEEE_8021QAZ_TSA_ETS)
			continue;

		stmmac_set_mtl_tx_queue_weight(priv, priv->hw, bw, i);
	}
}
void stmmac_dcb_update_netdev(struct stmmac_priv *priv)
{
	struct net_device *ndev = priv->dev;
	u8 num_tc;
	int i;

	if (!stmmac_dcb_ets_configured(priv->dcbnl_settings.prio_tc))
		return;

	num_tc = stmmac_dcb_num_tc(priv->dcbnl_settings.prio_tc);

	netdev_set_num_tc(ndev, num_tc);

	if (num_tc == 1) {
		/* the trivial default settings: the single TC spans all queues */
		netdev_set_tc_queue(ndev, 0, priv->plat->tx_queues_to_use, 0);
	} else {
		for (i = 0; i < num_tc; i++)
			netdev_set_tc_queue(ndev, i, 1, i);
	}

	for (i = 0; i < IEEE_8021QAZ_MAX_TCS; i++)
		netdev_set_prio_tc_map(ndev, i,
				       priv->dcbnl_settings.prio_tc[i]);
}

static int stmmac_ieee_setets(struct net_device *ndev, struct ieee_ets *ets)
{
	struct stmmac_priv *priv = netdev_priv(ndev);
	unsigned int old_real_num_tx_queues;
	struct ieee_ets old_settings;
	unsigned int ets_tc_count = 0;
	int old_num_tc;
	int budget = 0;
	int num_tc;
	int err;
	int i;

	/* Refuse setets if there is an active qdisc */
	if (priv->xmit_qdisc.enabled || (priv->est && priv->est->enable))
		return -EBUSY;

	/* Refuse setets if the platform data included AVB queues (there is
	 * no logic in this function to support peaceful co-existence)
	 */
	for (i = 0; i < priv->plat->tx_queues_to_use; i++)
		if (priv->plat->tx_queues_cfg[i].mode_to_use != MTL_QUEUE_DCB)
			return -EOPNOTSUPP;
	for (i = 0; i < priv->plat->rx_queues_to_use; i++)
		if (priv->plat->rx_queues_cfg[i].mode_to_use != MTL_QUEUE_DCB)
			return -EOPNOTSUPP;

	/* Every priority must map to a traffic class */
	if (!stmmac_dcb_ets_configured(ets->prio_tc))
		return -EINVAL;

	num_tc = stmmac_dcb_num_tc(ets->prio_tc);

	if (num_tc > min(priv->plat->tx_queues_to_use,
			 priv->plat->rx_queues_to_use))
		return -EINVAL;

	for (i = 0; i < num_tc; i++)
		if (ets->tc_tsa[i] != IEEE_8021QAZ_TSA_STRICT &&
		    ets->tc_tsa[i] != IEEE_8021QAZ_TSA_ETS)
			return -EOPNOTSUPP;

	/* Sanity check the bandwidth budgets for the ETS class */
	for (i = 0; i < num_tc; i++) {
		if (ets->tc_tsa[i] != IEEE_8021QAZ_TSA_ETS)
			continue;

		if (!ets->tc_tx_bw[i])
			return -EINVAL;

		ets_tc_count++;
		budget += ets->tc_tx_bw[i];
	}

	if (ets_tc_count) {
		if (num_tc < 2)
			return -EINVAL;

		if (budget > 100)
			return -EINVAL;

		/* Handle dwmac versions that cannot mix strict and ETS classes */
		if (ets_tc_count != num_tc && !priv->hw->mac->prog_mtl_tx_ets_mask)
			return -EOPNOTSUPP;
	}

	/* Save the previous configuration for the unwind */
	old_settings = priv->dcbnl_settings;
	old_num_tc = netdev_get_num_tc(ndev);
	old_real_num_tx_queues = ndev->real_num_tx_queues;

	priv->dcbnl_settings = *ets;

	err = netdev_set_num_tc(ndev, num_tc);
	if (err)
		goto err_unwind;

	stmmac_dcb_update_netdev(priv);

	err = netif_set_real_num_tx_queues(ndev,
					   priv->plat->tx_queues_to_use);
	if (err)
		goto err_unwind;

	stmmac_mac_reinit_tx_queues_prio(priv);
	stmmac_mac_config_rx_queues_prio(priv, -1);
	stmmac_fpe_map_preemption_class(priv, ndev, NULL, 0);
	stmmac_mac_config_flow_ctrl(priv);

	return 0;

err_unwind:
	priv->dcbnl_settings = old_settings;
	netdev_set_num_tc(ndev, old_num_tc);
	stmmac_dcb_update_netdev(priv);

	return err;
}

static int stmmac_ieee_getets(struct net_device *ndev, struct ieee_ets *ets)
{
	struct stmmac_priv *priv = netdev_priv(ndev);
	u8 num_tc;
	int i;

	/* The capacity is the constant TC capacity, not state */
	ets->ets_cap = min_t(u8, priv->plat->tx_queues_to_use,
			     priv->plat->rx_queues_to_use);

	memset(ets->tc_tsa, 0, sizeof(ets->tc_tsa));
	memset(ets->tc_tx_bw, 0, sizeof(ets->tc_tx_bw));
	memset(ets->prio_tc, 0, sizeof(ets->prio_tc));

	if (!stmmac_dcb_ets_configured(priv->dcbnl_settings.prio_tc))
		return 0;

	num_tc = stmmac_dcb_num_tc(priv->dcbnl_settings.prio_tc);

	for (i = 0; i < IEEE_8021QAZ_MAX_TCS; i++) {
		if (i < num_tc) {
			ets->tc_tsa[i] = priv->dcbnl_settings.tc_tsa[i];
			ets->tc_tx_bw[i] = priv->dcbnl_settings.tc_tx_bw[i];
		}
		ets->prio_tc[i] = priv->dcbnl_settings.prio_tc[i];
	}

	return 0;
}

static int stmmac_ieee_setpfc(struct net_device *ndev, struct ieee_pfc *pfc)
{
	struct stmmac_priv *priv = netdev_priv(ndev);

	/* The PFC mode bit and the per-priority arming are XGMAC hardware */
	if (!priv->hw->mac->pfc_ctrl)
		return -EOPNOTSUPP;

	priv->pause.pfc_en = pfc->pfc_en;
	stmmac_mac_config_flow_ctrl(priv);

	return 0;
}

static int stmmac_ieee_getpfc(struct net_device *ndev, struct ieee_pfc *pfc)
{
	struct stmmac_priv *priv = netdev_priv(ndev);
	int i;

	/* The capacity is the constant TC capacity, not state */
	pfc->pfc_cap = min_t(u8, priv->plat->tx_queues_to_use,
			     priv->plat->rx_queues_to_use);
	pfc->pfc_en = priv->pause.pfc_en;

	if (priv->dma_cap.rmon && priv->hw->mmc->read_pfc_counters)
		stmmac_mmc_read_pfc_counters(priv, priv->mmcaddr, &priv->mmc);

	for (i = 0; i < IEEE_8021QAZ_MAX_TCS; i++) {
		pfc->requests[i] = priv->mmc.mmc_tx_pfc_prio[i];
		pfc->indications[i] = priv->mmc.mmc_rx_pfc_prio[i];
	}

	return 0;
}

static const struct dcbnl_rtnl_ops stmmac_dcbnl_ops = {
	.ieee_setets = stmmac_ieee_setets,
	.ieee_getets = stmmac_ieee_getets,
	.ieee_setpfc = stmmac_ieee_setpfc,
	.ieee_getpfc = stmmac_ieee_getpfc,
};

void stmmac_dcb_register(struct stmmac_priv *priv)
{
	if (priv->dma_cap.dcben)
		priv->dev->dcbnl_ops = &stmmac_dcbnl_ops;
}
