/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright(c) 2025 STMicroelectronics
 */

#ifndef REMOTEPROC_TEE_H
#define REMOTEPROC_TEE_H

#include <linux/err.h>
#include <linux/firmware.h>
#include <linux/remoteproc.h>

#if IS_ENABLED(CONFIG_REMOTEPROC_TEE)

struct device *rproc_tee_get_device(const struct device_node *tee_np);
int rproc_tee_open_session(struct rproc *rproc,
			   const struct of_phandle_args *tee_phandle);
int rproc_tee_close_session(struct rproc *rproc);
int rproc_tee_parse_fw(struct rproc *rproc, const struct firmware *fw);
int rproc_tee_load_fw(struct rproc *rproc, const struct firmware *fw);
void rproc_tee_release_fw(struct rproc *rproc);
struct resource_table *rproc_tee_find_loaded_rsc_table(struct rproc *rproc,
						       const struct firmware *fw);
int rproc_tee_start(struct rproc *rproc);
int rproc_tee_stop(struct rproc *rproc);
#else

static inline struct device *rproc_tee_get_device(const struct device_node *tee_np)
{
	return ERR_PTR(-ENODEV);
}

static inline int rproc_tee_open_session(struct rproc *rproc,
					 const struct of_phandle_args *tee_phandle)
{
	/* This shouldn't be possible */
	WARN_ON(1);

	return -ENODEV;
}

static inline int rproc_tee_close_session(struct rproc *rproc)
{
	/* This shouldn't be possible */
	WARN_ON(1);

	return 0;
}

static inline int rproc_tee_parse_fw(struct rproc *rproc, const struct firmware *fw)
{
	/* This shouldn't be possible */
	WARN_ON(1);

	return 0;
}

static inline int rproc_tee_load_fw(struct rproc *rproc, const struct firmware *fw)
{
	/* This shouldn't be possible */
	WARN_ON(1);

	return 0;
}

static inline int rproc_tee_start(struct rproc *rproc)
{
	/* This shouldn't be possible */
	WARN_ON(1);

	return 0;
}

static inline int rproc_tee_stop(struct rproc *rproc)
{
	/* This shouldn't be possible */
	WARN_ON(1);

	return 0;
}

static inline void rproc_tee_release_fw(struct rproc *rproc)
{
	/* This shouldn't be possible */
	WARN_ON(1);
}

static inline struct resource_table *
rproc_tee_find_loaded_rsc_table(struct rproc *rproc, const struct firmware *fw)
{
	/* This shouldn't be possible */
	WARN_ON(1);

	return NULL;
}
#endif /* CONFIG_REMOTEPROC_TEE */
#endif /* REMOTEPROC_TEE_H */
