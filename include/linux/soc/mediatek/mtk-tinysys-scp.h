/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * MediaTek "tinysys" SCP (RISC-V system companion processor) IPI interface.
 */

#ifndef __SOC_MEDIATEK_MTK_TINYSYS_SCP_H
#define __SOC_MEDIATEK_MTK_TINYSYS_SCP_H

#include <linux/notifier.h>
#include <linux/types.h>

struct device;
struct mtk_tinysys_scp;

/* IPI channel ids shared with the SCP firmware */
enum mtk_tinysys_scp_ipi_id {
	MTK_SCP_IPI_IN_SCP_ERROR_INFO_1	= 20,
	MTK_SCP_IPI_IN_LOGGER_CTRL	= 21,
	MTK_SCP_IPI_IN_SCP_READY_1	= 22,
	MTK_SCP_IPI_OUT_SENSOR_CTRL	= 29,
	MTK_SCP_IPI_IN_SENSOR_CTRL	= 30,
	MTK_SCP_IPI_OUT_SENSOR_NOTIFY	= 31,
	MTK_SCP_IPI_IN_SENSOR_NOTIFY	= 32,
	MTK_SCP_IPI_COUNT		= 52,
};

/* notifier events */
#define MTK_SCP_EVENT_READY	0
#define MTK_SCP_EVENT_STOP	1

typedef void (*mtk_tinysys_scp_ipi_handler_t)(void *priv, const void *data,
					       unsigned int len);

struct mtk_tinysys_scp *mtk_tinysys_scp_get(struct device *dev);
int mtk_tinysys_scp_ipi_register(struct mtk_tinysys_scp *scp, unsigned int id,
				 mtk_tinysys_scp_ipi_handler_t handler,
				 void *priv);
void mtk_tinysys_scp_ipi_unregister(struct mtk_tinysys_scp *scp,
				    unsigned int id);
int mtk_tinysys_scp_ipi_send(struct mtk_tinysys_scp *scp, unsigned int id,
			     const void *data, unsigned int len);
unsigned int mtk_tinysys_scp_ipi_size(struct mtk_tinysys_scp *scp,
				      unsigned int id);
int mtk_tinysys_scp_register_notifier(struct mtk_tinysys_scp *scp,
				      struct notifier_block *nb);
void mtk_tinysys_scp_unregister_notifier(struct mtk_tinysys_scp *scp,
					 struct notifier_block *nb);

#endif
