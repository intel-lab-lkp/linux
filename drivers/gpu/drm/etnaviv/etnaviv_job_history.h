/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 Mecha Systems Pvt Ltd
 */

#ifndef __ETNAVIV_JOB_HISTORY_H__
#define __ETNAVIV_JOB_HISTORY_H__

struct drm_etnaviv_job_history;
struct drm_etnaviv_job_record;
struct etnaviv_file_private;
struct etnaviv_job_history;

struct etnaviv_job_history *
etnaviv_job_history_lookup(struct etnaviv_file_private *ctx, unsigned int pipe);
struct etnaviv_job_history *
etnaviv_job_history_get(struct etnaviv_job_history *history);
void etnaviv_job_history_put(struct etnaviv_job_history *history);
void etnaviv_job_history_add(struct etnaviv_job_history *history,
			     struct drm_etnaviv_job_record *record);
int etnaviv_job_history_read(struct etnaviv_file_private *ctx,
			     struct drm_etnaviv_job_history *args);

#endif /* __ETNAVIV_JOB_HISTORY_H__ */
