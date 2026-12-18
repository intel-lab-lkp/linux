/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Copyright (C) 2019 BayLibre, SAS
 * Author: Neil Armstrong <narmstrong@baylibre.com>
 */

#ifndef __MESON_RDMA_H
#define __MESON_RDMA_H

#include <linux/types.h>

struct meson_drm;
struct meson_rdma_channel;

enum meson_rdma_trigger_type {
	MESON_RDMA_TRIGGER_VIU1_VSYNC,
	MESON_RDMA_TRIGGER_VDIN0_VSYNC,
	MESON_RDMA_TRIGGER_VDIN1_VSYNC,
	MESON_RDMA_TRIGGER_VD1_WR_IRQ,
	MESON_RDMA_TRIGGER_DI_PRE_IRQ,
	MESON_RDMA_TRIGGER_VIU1_LINE_N_IRQ,
	MESON_RDMA_TRIGGER_DI_POST_IRQ,
	MESON_RDMA_TRIGGER_VD0_WR_IRQ,
};

int meson_rdma_init(struct meson_drm *priv);
void meson_rdma_free(struct meson_drm *priv);
void meson_rdma_setup(struct meson_drm *priv);
void meson_rdma_reset(struct meson_drm *priv);
void meson_rdma_stop(struct meson_drm *priv);

void meson_rdma_writel_sync(struct meson_drm *priv, uint32_t val, uint32_t reg);
void meson_rdma_flush(struct meson_drm *priv);

int meson_rdma_start(struct meson_rdma_channel *ch);
int meson_rdma_channel_config(struct meson_rdma_channel *ch,
			      enum meson_rdma_trigger_type trig,
			      bool write, bool addr_type);
void meson_rdma_channel_stop(struct meson_rdma_channel *ch);

void meson_rdma_channel_set_callback(struct meson_rdma_channel *ch,
				     void (*cb)(void *), void *data);
struct meson_rdma_channel *meson_rdma_channel_register(struct meson_drm *priv);
void meson_rdma_channel_unregister(struct meson_rdma_channel *ch);
int meson_rdma_manager_init(struct meson_drm *priv);
void meson_rdma_manager_remove(struct meson_drm *priv);

int meson_rdma_append_register(struct meson_rdma_channel *ch, u32 reg, u32 val);
int meson_rdma_write_register(struct meson_rdma_channel *ch, u32 reg, u32 val);
u32 meson_rdma_cached_read(struct meson_rdma_channel *ch, u32 reg);
int meson_rdma_write_register_bits(struct meson_rdma_channel *ch, u32 mask, u32 val, u32 reg);

#endif /* __MESON_RDMA_H */
