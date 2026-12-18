// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/* Copyright (c) 2021, Mellanox Technologies inc. All rights reserved. */

#include "rx_res.h"
#include "channels.h"
#include "params.h"

struct mlx5e_rx_res {
	struct mlx5_core_dev *mdev; /* primary */
	enum mlx5e_rx_res_features features;
	unsigned int max_nch;
	u32 drop_rqn;

	struct mlx5e_packet_merge_param pkt_merge_param;
	struct rw_semaphore pkt_merge_param_sem;

	struct mlx5e_rss *rss[MLX5E_MAX_NUM_RSS];
	bool rss_active;
	u32 *rss_rqns;
	u32 *rss_vhca_ids;
	unsigned int rss_nch;

	struct {
		struct mlx5e_rqt direct_rqt;
		struct mlx5e_tir direct_tir;
		struct mlx5e_tir arfs_tir[MLX5E_RX_RES_NUM_ARFS_TT];
	} *channels;

	struct {
		struct mlx5e_rqt rqt;
		struct mlx5e_tir tir;
	} ptp;
};

/* arfs_tir[] is indexed by traffic type: the aRFS traffic types must be the
 * first entries of enum mlx5_traffic_types.
 */
static_assert(MLX5_TT_IPV4_TCP == 0 && MLX5_TT_IPV6_TCP == 1 &&
	      MLX5_TT_IPV4_UDP == 2 && MLX5_TT_IPV6_UDP == 3);

static bool mlx5e_rx_res_is_arfs_tt(enum mlx5_traffic_types tt)
{
	return (unsigned int)tt < MLX5E_RX_RES_NUM_ARFS_TT;
}

static bool mlx5e_rx_res_has_arfs_tirs(struct mlx5e_rx_res *res)
{
	return res->features & MLX5E_RX_RES_FEATURE_ARFS;
}

static void mlx5e_rx_res_arfs_build_rss(struct mlx5e_rx_res *res,
					struct mlx5e_tir_builder *builder,
					enum mlx5_traffic_types tt)
{
	struct mlx5e_rss_params_traffic_type rss_tt;
	struct mlx5e_rss_params_hash rss_hash;

	rss_hash = mlx5e_rss_get_hash(res->rss[0]);
	rss_tt = mlx5e_rss_get_default_tt_config(tt);
	rss_tt.rx_hash_fields = mlx5e_rss_get_hash_fields(res->rss[0], tt);
	mlx5e_tir_builder_build_rss(builder, &rss_hash, &rss_tt, false);
}

/* Re-apply rss[0]'s hash function, key and fields for traffic type @tt to
 * that type's aRFS TIR on all channels. No-op if @tt has no aRFS TIRs.
 */
static int mlx5e_rx_res_arfs_tirs_update_hash(struct mlx5e_rx_res *res,
					      enum mlx5_traffic_types tt)
{
	struct mlx5e_tir_builder *builder;
	int err, final_err = 0;
	unsigned int ix;

	if (!mlx5e_rx_res_has_arfs_tirs(res) || !mlx5e_rx_res_is_arfs_tt(tt))
		return 0;

	builder = mlx5e_tir_builder_alloc(true);
	if (!builder) {
		mlx5_core_warn(res->mdev,
			       "Failed to update hash of aRFS TIRs, tt %d: err = %d\n",
			       tt, -ENOMEM);
		return -ENOMEM;
	}

	mlx5e_rx_res_arfs_build_rss(res, builder, tt);

	for (ix = 0; ix < res->max_nch; ix++) {
		struct mlx5e_tir *tir = &res->channels[ix].arfs_tir[tt];

		err = mlx5e_tir_modify(tir, builder);
		if (err) {
			mlx5_core_warn(res->mdev,
				       "Failed to update hash of aRFS TIR %#x for channel %u, tt %d: err = %d\n",
				       mlx5e_tir_get_tirn(tir), ix, tt, err);
			final_err = final_err ? : err;
		}
	}

	mlx5e_tir_builder_free(builder);
	return final_err;
}

/* API for rx_res_rss_* */

static u32 *get_vhca_ids(struct mlx5e_rx_res *res, int offset)
{
	bool multi_vhca = res->features & MLX5E_RX_RES_FEATURE_MULTI_VHCA;

	return multi_vhca ? res->rss_vhca_ids + offset : NULL;
}

/* Updates the indirection table SW shadow, does not update the HW resources yet
 */
void mlx5e_rx_res_rss_update_num_channels(struct mlx5e_rx_res *res, u32 nch,
					  struct net_device *netdev)
{
	u32 new_size = mlx5e_rqt_size(res->mdev, nch);
	int i;

	WARN_ON_ONCE(res->rss_active);

	/* Default context: fold/unfold user-configured table, then update size
	 * and reset to uniform when unconfigured.
	 */
	mlx5e_rss_indir_resize(res->rss[0], netdev, new_size);

	/* mlx5e_rss_indir_resize() is a no-op when the table is not
	 * user-configured. actual_table_size is updated after the resize
	 * because ethtool_rxfh_indir_resize() uses it as the old size to
	 * replicate the pattern; updating it first would make the grow a no-op.
	 * It must be updated before mlx5e_rss_set_indir_uniform() so that
	 * the uniform fill covers all new entries, not just the old ones.
	 */
	mlx5e_rss_set_indir_actual_size(res->rss[0], new_size);
	if (!netif_is_rxfh_configured(netdev))
		mlx5e_rss_set_indir_uniform(res->rss[0], nch);

	/* Non-default contexts */
	for (i = 1; i < MLX5E_MAX_NUM_RSS; i++) {
		if (res->rss[i]) {
			mlx5e_rss_ctx_resize(res->rss[i], new_size);
			mlx5e_rss_set_indir_actual_size(res->rss[i], new_size);
		}
	}
}

static int mlx5e_rx_res_rss_init_def(struct mlx5e_rx_res *res,
				     unsigned int init_nch)
{
	bool inner_ft_support = res->features & MLX5E_RX_RES_FEATURE_INNER_FT;
	struct mlx5e_rss_init_params init_params;
	struct mlx5e_rss_params rss_params;
	struct mlx5e_rss *rss;

	if (WARN_ON(res->rss[0]))
		return -EINVAL;

	init_params = (struct mlx5e_rss_init_params) {
		.type = MLX5E_RSS_INIT_TIRS,
		.pkt_merge_param = &res->pkt_merge_param,
		.nch = init_nch,
		.max_nch = res->max_nch,
	};

	rss_params = (struct mlx5e_rss_params) {
		.inner_ft_support = inner_ft_support,
		.drop_rqn = res->drop_rqn,
		.self_lb_blk =
			res->features & MLX5E_RX_RES_FEATURE_SELF_LB_BLOCK,
	};

	rss = mlx5e_rss_init(res->mdev, &rss_params, &init_params);
	if (IS_ERR(rss))
		return PTR_ERR(rss);

	mlx5e_rss_set_indir_uniform(rss, init_params.nch);

	res->rss[0] = rss;

	return 0;
}

int mlx5e_rx_res_rss_init(struct mlx5e_rx_res *res, u32 rss_idx, unsigned int init_nch)
{
	bool inner_ft_support = res->features & MLX5E_RX_RES_FEATURE_INNER_FT;
	struct mlx5e_rss_init_params init_params;
	struct mlx5e_rss_params rss_params;
	struct mlx5e_rss *rss;

	if (WARN_ON_ONCE(res->rss[rss_idx]))
		return -ENOSPC;

	init_params = (struct mlx5e_rss_init_params) {
		.type = MLX5E_RSS_INIT_NO_TIRS,
		.pkt_merge_param = &res->pkt_merge_param,
		.nch = init_nch,
		.max_nch = res->max_nch,
	};

	rss_params = (struct mlx5e_rss_params) {
		.inner_ft_support = inner_ft_support,
		.drop_rqn = res->drop_rqn,
		.self_lb_blk =
			res->features & MLX5E_RX_RES_FEATURE_SELF_LB_BLOCK,
	};

	rss = mlx5e_rss_init(res->mdev, &rss_params, &init_params);
	if (IS_ERR(rss))
		return PTR_ERR(rss);

	mlx5e_rss_set_indir_uniform(rss, init_params.nch);
	if (res->rss_active) {
		u32 *vhca_ids = get_vhca_ids(res, 0);

		mlx5e_rss_enable(rss, res->rss_rqns, vhca_ids, res->rss_nch);
	}

	res->rss[rss_idx] = rss;

	return 0;
}

static int __mlx5e_rx_res_rss_destroy(struct mlx5e_rx_res *res, u32 rss_idx)
{
	struct mlx5e_rss *rss = res->rss[rss_idx];
	int err;

	err = mlx5e_rss_cleanup(rss);
	if (err)
		return err;

	res->rss[rss_idx] = NULL;

	return 0;
}

int mlx5e_rx_res_rss_destroy(struct mlx5e_rx_res *res, u32 rss_idx)
{
	struct mlx5e_rss *rss;

	if (rss_idx >= MLX5E_MAX_NUM_RSS)
		return -EINVAL;

	rss = res->rss[rss_idx];
	if (!rss)
		return -EINVAL;

	return __mlx5e_rx_res_rss_destroy(res, rss_idx);
}

static void mlx5e_rx_res_rss_destroy_all(struct mlx5e_rx_res *res)
{
	int i;

	for (i = 0; i < MLX5E_MAX_NUM_RSS; i++) {
		struct mlx5e_rss *rss = res->rss[i];
		int err;

		if (!rss)
			continue;

		err = __mlx5e_rx_res_rss_destroy(res, i);
		if (err) {
			unsigned int refcount;

			refcount = mlx5e_rss_refcnt_read(rss);
			mlx5_core_warn(res->mdev,
				       "Failed to destroy RSS context %d, refcount = %u, err = %d\n",
				       i, refcount, err);
		}
	}
}

static void mlx5e_rx_res_rss_enable(struct mlx5e_rx_res *res)
{
	int i;

	res->rss_active = true;

	for (i = 0; i < MLX5E_MAX_NUM_RSS; i++) {
		struct mlx5e_rss *rss = res->rss[i];
		u32 *vhca_ids;

		if (!rss)
			continue;
		vhca_ids = get_vhca_ids(res, 0);
		mlx5e_rss_enable(rss, res->rss_rqns, vhca_ids, res->rss_nch);
	}
}

static void mlx5e_rx_res_rss_disable(struct mlx5e_rx_res *res)
{
	int i;

	res->rss_active = false;

	for (i = 0; i < MLX5E_MAX_NUM_RSS; i++) {
		struct mlx5e_rss *rss = res->rss[i];

		if (!rss)
			continue;
		mlx5e_rss_disable(rss);
	}
}

void mlx5e_rx_res_rss_get_rxfh(struct mlx5e_rx_res *res, u32 rss_idx,
			       u32 *indir, u8 *key, u8 *hfunc, bool *symmetric)
{
	struct mlx5e_rss *rss = NULL;

	if (rss_idx < MLX5E_MAX_NUM_RSS)
		rss = res->rss[rss_idx];
	if (WARN_ON_ONCE(!rss))
		return;

	mlx5e_rss_get_rxfh(rss, indir, key, hfunc, symmetric);
}

int mlx5e_rx_res_rss_set_rxfh(struct mlx5e_rx_res *res, u32 rss_idx,
			      const u32 *indir, const u8 *key, const u8 *hfunc,
			      const bool *symmetric)
{
	u32 *vhca_ids = get_vhca_ids(res, 0);
	enum mlx5_traffic_types tt;
	struct mlx5e_rss *rss;
	int err, final_err = 0;

	if (rss_idx >= MLX5E_MAX_NUM_RSS)
		return -EINVAL;

	rss = res->rss[rss_idx];
	if (!rss)
		return -ENOENT;

	err = mlx5e_rss_set_rxfh(rss, indir, key, hfunc, symmetric,
				 res->rss_rqns, vhca_ids, res->rss_nch);
	if (err || rss_idx != 0 || !(key || hfunc || symmetric))
		return err;

	/* aRFS TIRs hash like rss[0]; keep them in sync. */
	for (tt = 0; tt < MLX5E_RX_RES_NUM_ARFS_TT; tt++) {
		err = mlx5e_rx_res_arfs_tirs_update_hash(res, tt);
		final_err = final_err ? : err;
	}
	return final_err;
}

int mlx5e_rx_res_rss_get_hash_fields(struct mlx5e_rx_res *res, u32 rss_idx,
				     enum mlx5_traffic_types tt)
{
	struct mlx5e_rss *rss;

	if (rss_idx >= MLX5E_MAX_NUM_RSS)
		return -EINVAL;

	rss = res->rss[rss_idx];
	if (!rss)
		return -ENOENT;

	return mlx5e_rss_get_hash_fields(rss, tt);
}

int mlx5e_rx_res_rss_set_hash_fields(struct mlx5e_rx_res *res, u32 rss_idx,
				     enum mlx5_traffic_types tt, u8 rx_hash_fields)
{
	struct mlx5e_rss *rss;
	int err;

	if (rss_idx >= MLX5E_MAX_NUM_RSS)
		return -EINVAL;

	rss = res->rss[rss_idx];
	if (!rss)
		return -ENOENT;

	err = mlx5e_rss_set_hash_fields(rss, tt, rx_hash_fields);
	if (err || rss_idx != 0)
		return err;

	/* aRFS TIRs hash like rss[0]; keep them in sync. */
	return mlx5e_rx_res_arfs_tirs_update_hash(res, tt);
}

int mlx5e_rx_res_rss_cnt(struct mlx5e_rx_res *res)
{
	int i, cnt;

	cnt = 0;
	for (i = 0; i < MLX5E_MAX_NUM_RSS; i++)
		if (res->rss[i])
			cnt++;

	return cnt;
}

int mlx5e_rx_res_rss_index(struct mlx5e_rx_res *res, struct mlx5e_rss *rss)
{
	int i;

	if (!rss)
		return -EINVAL;

	for (i = 0; i < MLX5E_MAX_NUM_RSS; i++)
		if (rss == res->rss[i])
			return i;

	return -ENOENT;
}

struct mlx5e_rss *mlx5e_rx_res_rss_get(struct mlx5e_rx_res *res, u32 rss_idx)
{
	if (rss_idx >= MLX5E_MAX_NUM_RSS)
		return NULL;

	return res->rss[rss_idx];
}

/* End of API rx_res_rss_* */

static void mlx5e_rx_res_free(struct mlx5e_rx_res *res)
{
	kvfree(res->rss_vhca_ids);
	kvfree(res->rss_rqns);
	kvfree(res);
}

static struct mlx5e_rx_res *mlx5e_rx_res_alloc(struct mlx5_core_dev *mdev, unsigned int max_nch,
					       bool multi_vhca)
{
	struct mlx5e_rx_res *rx_res;

	rx_res = kvzalloc_obj(*rx_res);
	if (!rx_res)
		return NULL;

	rx_res->rss_rqns = kvzalloc_objs(*rx_res->rss_rqns, max_nch);
	if (!rx_res->rss_rqns) {
		kvfree(rx_res);
		return NULL;
	}

	if (multi_vhca) {
		rx_res->rss_vhca_ids = kvzalloc_objs(*rx_res->rss_vhca_ids,
						     max_nch);
		if (!rx_res->rss_vhca_ids) {
			kvfree(rx_res->rss_rqns);
			kvfree(rx_res);
			return NULL;
		}
	}

	return rx_res;
}

static int mlx5e_rx_res_channels_init(struct mlx5e_rx_res *res)
{
	bool inner_ft_support = res->features & MLX5E_RX_RES_FEATURE_INNER_FT;
	bool self_lb_blk = res->features & MLX5E_RX_RES_FEATURE_SELF_LB_BLOCK;
	struct mlx5e_tir_builder *builder;
	int err = 0;
	int ix;

	builder = mlx5e_tir_builder_alloc(false);
	if (!builder)
		return -ENOMEM;

	res->channels = kvzalloc_objs(*res->channels, res->max_nch);
	if (!res->channels) {
		err = -ENOMEM;
		goto out;
	}

	for (ix = 0; ix < res->max_nch; ix++) {
		err = mlx5e_rqt_init_direct(&res->channels[ix].direct_rqt,
					    res->mdev, false, res->drop_rqn,
					    mlx5e_rqt_size(res->mdev, res->max_nch));
		if (err) {
			mlx5_core_warn(res->mdev, "Failed to create a direct RQT: err = %d, ix = %u\n",
				       err, ix);
			goto err_destroy_direct_rqts;
		}
	}

	for (ix = 0; ix < res->max_nch; ix++) {
		mlx5e_tir_builder_build_rqt(builder, res->mdev->mlx5e_res.hw_objs.td.tdn,
					    mlx5e_rqt_get_rqtn(&res->channels[ix].direct_rqt),
					    inner_ft_support);
		mlx5e_tir_builder_build_packet_merge(builder, &res->pkt_merge_param);
		mlx5e_tir_builder_build_self_lb_block(builder, self_lb_blk,
						      self_lb_blk);
		mlx5e_tir_builder_build_direct(builder);

		err = mlx5e_tir_init(&res->channels[ix].direct_tir, builder, res->mdev, true);
		if (err) {
			mlx5_core_warn(res->mdev, "Failed to create a direct TIR: err = %d, ix = %u\n",
				       err, ix);
			goto err_destroy_direct_tirs;
		}

		mlx5e_tir_builder_clear(builder);
	}

	goto out;

err_destroy_direct_tirs:
	while (--ix >= 0)
		mlx5e_tir_destroy(&res->channels[ix].direct_tir);

	ix = res->max_nch;
err_destroy_direct_rqts:
	while (--ix >= 0)
		mlx5e_rqt_destroy(&res->channels[ix].direct_rqt);

	kvfree(res->channels);

out:
	mlx5e_tir_builder_free(builder);

	return err;
}

static int mlx5e_rx_res_ptp_init(struct mlx5e_rx_res *res)
{
	bool inner_ft_support = res->features & MLX5E_RX_RES_FEATURE_INNER_FT;
	struct mlx5e_tir_builder *builder;
	int err;

	builder = mlx5e_tir_builder_alloc(false);
	if (!builder)
		return -ENOMEM;

	err = mlx5e_rqt_init_direct(&res->ptp.rqt, res->mdev, false, res->drop_rqn,
				    mlx5e_rqt_size(res->mdev, res->max_nch));
	if (err)
		goto out;

	/* Separated from the channels RQs, does not share pkt_merge state with them */
	mlx5e_tir_builder_build_rqt(builder, res->mdev->mlx5e_res.hw_objs.td.tdn,
				    mlx5e_rqt_get_rqtn(&res->ptp.rqt),
				    inner_ft_support);
	mlx5e_tir_builder_build_direct(builder);

	err = mlx5e_tir_init(&res->ptp.tir, builder, res->mdev, true);
	if (err)
		goto err_destroy_ptp_rqt;

	goto out;

err_destroy_ptp_rqt:
	mlx5e_rqt_destroy(&res->ptp.rqt);

out:
	mlx5e_tir_builder_free(builder);
	return err;
}

static void mlx5e_rx_res_channels_destroy(struct mlx5e_rx_res *res)
{
	unsigned int ix;

	for (ix = 0; ix < res->max_nch; ix++) {
		mlx5e_tir_destroy(&res->channels[ix].direct_tir);
		mlx5e_rqt_destroy(&res->channels[ix].direct_rqt);
	}

	kvfree(res->channels);
}

static void mlx5e_rx_res_arfs_tirs_destroy(struct mlx5e_rx_res *res,
					   unsigned int nch)
{
	unsigned int ix;
	int tt;

	if (!mlx5e_rx_res_has_arfs_tirs(res))
		return;

	for (ix = 0; ix < nch; ix++)
		for (tt = 0; tt < MLX5E_RX_RES_NUM_ARFS_TT; tt++)
			mlx5e_tir_destroy(&res->channels[ix].arfs_tir[tt]);
}

/* Per channel and per aRFS traffic type, create a TIR that points to the
 * channel's direct RQT and hashes with rss[0]'s parameters. Packets steered
 * by aRFS then carry the same skb->hash as on the RSS path.
 */
static int mlx5e_rx_res_arfs_tirs_init(struct mlx5e_rx_res *res)
{
	bool inner_ft_support = res->features & MLX5E_RX_RES_FEATURE_INNER_FT;
	bool self_lb_blk = res->features & MLX5E_RX_RES_FEATURE_SELF_LB_BLOCK;
	const struct mlx5e_packet_merge_param *merge = &res->pkt_merge_param;
	u32 tdn = res->mdev->mlx5e_res.hw_objs.td.tdn;
	struct mlx5e_tir_builder *builder;
	unsigned int ix;
	int err = 0;
	int tt;

	if (!mlx5e_rx_res_has_arfs_tirs(res))
		return 0;

	builder = mlx5e_tir_builder_alloc(false);
	if (!builder)
		return -ENOMEM;

	for (ix = 0; ix < res->max_nch; ix++) {
		u32 rqtn = mlx5e_rqt_get_rqtn(&res->channels[ix].direct_rqt);
		struct mlx5e_tir *tirs = res->channels[ix].arfs_tir;

		for (tt = 0; tt < MLX5E_RX_RES_NUM_ARFS_TT; tt++) {
			mlx5e_tir_builder_build_rqt(builder, tdn, rqtn,
						    inner_ft_support);
			mlx5e_tir_builder_build_packet_merge(builder, merge);
			mlx5e_tir_builder_build_self_lb_block(builder,
							      self_lb_blk,
							      self_lb_blk);
			mlx5e_rx_res_arfs_build_rss(res, builder, tt);

			err = mlx5e_tir_init(&tirs[tt], builder, res->mdev,
					     true);
			mlx5e_tir_builder_clear(builder);
			if (err) {
				mlx5_core_warn(res->mdev,
					       "Failed to create an aRFS TIR: err = %d, ix = %u, tt = %d\n",
					       err, ix, tt);
				while (--tt >= 0)
					mlx5e_tir_destroy(&tirs[tt]);
				mlx5e_rx_res_arfs_tirs_destroy(res, ix);
				goto out;
			}
		}
	}

out:
	mlx5e_tir_builder_free(builder);
	return err;
}

static void mlx5e_rx_res_ptp_destroy(struct mlx5e_rx_res *res)
{
	mlx5e_tir_destroy(&res->ptp.tir);
	mlx5e_rqt_destroy(&res->ptp.rqt);
}

struct mlx5e_rx_res *
mlx5e_rx_res_create(struct mlx5_core_dev *mdev, enum mlx5e_rx_res_features features,
		    unsigned int max_nch, u32 drop_rqn,
		    const struct mlx5e_packet_merge_param *pkt_merge_param,
		    unsigned int init_nch)
{
	bool multi_vhca = features & MLX5E_RX_RES_FEATURE_MULTI_VHCA;
	struct mlx5e_rx_res *res;
	int err;

	res = mlx5e_rx_res_alloc(mdev, max_nch, multi_vhca);
	if (!res)
		return ERR_PTR(-ENOMEM);

	res->mdev = mdev;
	res->features = features;
	res->max_nch = max_nch;
	res->drop_rqn = drop_rqn;

	res->pkt_merge_param = *pkt_merge_param;
	init_rwsem(&res->pkt_merge_param_sem);

	err = mlx5e_rx_res_rss_init_def(res, init_nch);
	if (err)
		goto err_rx_res_free;

	err = mlx5e_rx_res_channels_init(res);
	if (err)
		goto err_rss_destroy;

	/* aRFS TIRs are optional: without them aRFS rules use the direct
	 * TIRs, as before.
	 */
	err = mlx5e_rx_res_arfs_tirs_init(res);
	if (err) {
		mlx5_core_warn(mdev,
			       "Failed to create aRFS TIRs, err = %d; aRFS will use direct TIRs\n",
			       err);
		res->features &= ~MLX5E_RX_RES_FEATURE_ARFS;
	}

	err = mlx5e_rx_res_ptp_init(res);
	if (err)
		goto err_arfs_tirs_destroy;

	return res;

err_arfs_tirs_destroy:
	mlx5e_rx_res_arfs_tirs_destroy(res, res->max_nch);
	mlx5e_rx_res_channels_destroy(res);
err_rss_destroy:
	__mlx5e_rx_res_rss_destroy(res, 0);
err_rx_res_free:
	mlx5e_rx_res_free(res);
	return ERR_PTR(err);
}

void mlx5e_rx_res_destroy(struct mlx5e_rx_res *res)
{
	mlx5e_rx_res_ptp_destroy(res);
	mlx5e_rx_res_arfs_tirs_destroy(res, res->max_nch);
	mlx5e_rx_res_channels_destroy(res);
	mlx5e_rx_res_rss_destroy_all(res);
	mlx5e_rx_res_free(res);
}

unsigned int mlx5e_rx_res_get_max_nch(struct mlx5e_rx_res *res)
{
	return res->max_nch;
}

u32 mlx5e_rx_res_get_tirn_direct(struct mlx5e_rx_res *res, unsigned int ix)
{
	return mlx5e_tir_get_tirn(&res->channels[ix].direct_tir);
}

u32 mlx5e_rx_res_get_tirn_arfs(struct mlx5e_rx_res *res, unsigned int ix,
			       enum mlx5_traffic_types tt)
{
	if (!mlx5e_rx_res_has_arfs_tirs(res) || !mlx5e_rx_res_is_arfs_tt(tt))
		return mlx5e_rx_res_get_tirn_direct(res, ix);

	return mlx5e_tir_get_tirn(&res->channels[ix].arfs_tir[tt]);
}

u32 mlx5e_rx_res_get_tirn_rss(struct mlx5e_rx_res *res, enum mlx5_traffic_types tt)
{
	struct mlx5e_rss *rss = res->rss[0];

	return mlx5e_rss_get_tirn(rss, tt, false);
}

u32 mlx5e_rx_res_get_tirn_rss_inner(struct mlx5e_rx_res *res, enum mlx5_traffic_types tt)
{
	struct mlx5e_rss *rss = res->rss[0];

	return mlx5e_rss_get_tirn(rss, tt, true);
}

u32 mlx5e_rx_res_get_tirn_ptp(struct mlx5e_rx_res *res)
{
	WARN_ON(!(res->features & MLX5E_RX_RES_FEATURE_PTP));
	return mlx5e_tir_get_tirn(&res->ptp.tir);
}

u32 mlx5e_rx_res_get_rqtn_direct(struct mlx5e_rx_res *res, unsigned int ix)
{
	return mlx5e_rqt_get_rqtn(&res->channels[ix].direct_rqt);
}

static void mlx5e_rx_res_channel_activate_direct(struct mlx5e_rx_res *res,
						 struct mlx5e_channels *chs,
						 unsigned int ix)
{
	u32 *vhca_id = get_vhca_ids(res, ix);
	u32 rqn = res->rss_rqns[ix];
	int err;

	err = mlx5e_rqt_redirect_direct(&res->channels[ix].direct_rqt, rqn, vhca_id);
	if (err)
		mlx5_core_warn(res->mdev, "Failed to redirect direct RQT %#x to RQ %#x (channel %u): err = %d\n",
			       mlx5e_rqt_get_rqtn(&res->channels[ix].direct_rqt),
			       rqn, ix, err);
}

static void mlx5e_rx_res_channel_deactivate_direct(struct mlx5e_rx_res *res,
						   unsigned int ix)
{
	int err;

	err = mlx5e_rqt_redirect_direct(&res->channels[ix].direct_rqt, res->drop_rqn, NULL);
	if (err)
		mlx5_core_warn(res->mdev, "Failed to redirect direct RQT %#x to drop RQ %#x (channel %u): err = %d\n",
			       mlx5e_rqt_get_rqtn(&res->channels[ix].direct_rqt),
			       res->drop_rqn, ix, err);
}

void mlx5e_rx_res_channels_activate(struct mlx5e_rx_res *res, struct mlx5e_channels *chs)
{
	unsigned int nch, ix;
	int err;

	nch = mlx5e_channels_get_num(chs);

	for (ix = 0; ix < chs->num; ix++) {
		u32 *vhca_id = get_vhca_ids(res, ix);

		if (mlx5e_channels_is_xsk(chs, ix))
			mlx5e_channels_get_xsk_rqn(chs, ix, &res->rss_rqns[ix], vhca_id);
		else
			mlx5e_channels_get_regular_rqn(chs, ix, &res->rss_rqns[ix], vhca_id);
	}
	res->rss_nch = chs->num;

	mlx5e_rx_res_rss_enable(res);

	for (ix = 0; ix < nch; ix++)
		mlx5e_rx_res_channel_activate_direct(res, chs, ix);

	if (res->features & MLX5E_RX_RES_FEATURE_PTP) {
		u32 rqn;

		if (!mlx5e_channels_get_ptp_rqn(chs, &rqn))
			rqn = res->drop_rqn;

		err = mlx5e_rqt_redirect_direct(&res->ptp.rqt, rqn, NULL);
		if (err)
			mlx5_core_warn(res->mdev, "Failed to redirect direct RQT %#x to RQ %#x (PTP): err = %d\n",
				       mlx5e_rqt_get_rqtn(&res->ptp.rqt),
				       rqn, err);
	}
}

void mlx5e_rx_res_channels_deactivate(struct mlx5e_rx_res *res)
{
	unsigned int ix;
	int err;

	mlx5e_rx_res_rss_disable(res);

	for (ix = 0; ix < res->rss_nch; ix++)
		mlx5e_rx_res_channel_deactivate_direct(res, ix);

	if (res->features & MLX5E_RX_RES_FEATURE_PTP) {
		err = mlx5e_rqt_redirect_direct(&res->ptp.rqt, res->drop_rqn, NULL);
		if (err)
			mlx5_core_warn(res->mdev, "Failed to redirect direct RQT %#x to drop RQ %#x (PTP): err = %d\n",
				       mlx5e_rqt_get_rqtn(&res->ptp.rqt),
				       res->drop_rqn, err);
	}
}

void mlx5e_rx_res_xsk_update(struct mlx5e_rx_res *res, struct mlx5e_channels *chs,
			     unsigned int ix, bool xsk)
{
	u32 *vhca_id = get_vhca_ids(res, ix);

	if (xsk)
		mlx5e_channels_get_xsk_rqn(chs, ix, &res->rss_rqns[ix], vhca_id);
	else
		mlx5e_channels_get_regular_rqn(chs, ix, &res->rss_rqns[ix], vhca_id);

	mlx5e_rx_res_rss_enable(res);

	mlx5e_rx_res_channel_activate_direct(res, chs, ix);
}

int mlx5e_rx_res_packet_merge_set_param(struct mlx5e_rx_res *res,
					struct mlx5e_packet_merge_param *pkt_merge_param)
{
	struct mlx5e_tir_builder *builder;
	int tt, err, final_err;
	unsigned int ix;

	builder = mlx5e_tir_builder_alloc(true);
	if (!builder)
		return -ENOMEM;

	down_write(&res->pkt_merge_param_sem);
	res->pkt_merge_param = *pkt_merge_param;

	mlx5e_tir_builder_build_packet_merge(builder, pkt_merge_param);

	final_err = 0;

	for (ix = 0; ix < MLX5E_MAX_NUM_RSS; ix++) {
		struct mlx5e_rss *rss = res->rss[ix];

		if (!rss)
			continue;

		err = mlx5e_rss_packet_merge_set_param(rss, pkt_merge_param);
		if (err)
			final_err = final_err ? : err;
	}

	for (ix = 0; ix < res->max_nch; ix++) {
		err = mlx5e_tir_modify(&res->channels[ix].direct_tir, builder);
		if (err) {
			mlx5_core_warn(res->mdev, "Failed to update packet merge state of direct TIR %#x for channel %u: err = %d\n",
				       mlx5e_tir_get_tirn(&res->channels[ix].direct_tir), ix, err);
			if (!final_err)
				final_err = err;
		}

		if (!mlx5e_rx_res_has_arfs_tirs(res))
			continue;

		for (tt = 0; tt < MLX5E_RX_RES_NUM_ARFS_TT; tt++) {
			struct mlx5e_tir *tir = &res->channels[ix].arfs_tir[tt];

			err = mlx5e_tir_modify(tir, builder);
			if (err) {
				mlx5_core_warn(res->mdev,
					       "Failed to update packet merge state of aRFS TIR %#x for channel %u: err = %d\n",
					       mlx5e_tir_get_tirn(tir),
					       ix, err);
				if (!final_err)
					final_err = err;
			}
		}
	}

	up_write(&res->pkt_merge_param_sem);
	mlx5e_tir_builder_free(builder);
	return final_err;
}

struct mlx5e_rss_params_hash mlx5e_rx_res_get_current_hash(struct mlx5e_rx_res *res)
{
	return mlx5e_rss_get_hash(res->rss[0]);
}

int mlx5e_rx_res_tls_tir_create(struct mlx5e_rx_res *res, unsigned int rxq,
				struct mlx5e_tir *tir)
{
	bool inner_ft_support = res->features & MLX5E_RX_RES_FEATURE_INNER_FT;
	struct mlx5e_tir_builder *builder;
	u32 rqtn;
	int err;

	builder = mlx5e_tir_builder_alloc(false);
	if (!builder)
		return -ENOMEM;

	rqtn = mlx5e_rx_res_get_rqtn_direct(res, rxq);

	mlx5e_tir_builder_build_rqt(builder, res->mdev->mlx5e_res.hw_objs.td.tdn, rqtn,
				    inner_ft_support);
	mlx5e_tir_builder_build_direct(builder);
	mlx5e_tir_builder_build_tls(builder);
	down_read(&res->pkt_merge_param_sem);
	mlx5e_tir_builder_build_packet_merge(builder, &res->pkt_merge_param);
	err = mlx5e_tir_init(tir, builder, res->mdev, false);
	up_read(&res->pkt_merge_param_sem);

	mlx5e_tir_builder_free(builder);

	return err;
}
