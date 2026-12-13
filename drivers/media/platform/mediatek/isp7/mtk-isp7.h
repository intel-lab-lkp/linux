/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MTK_ISP7_H__
#define __MTK_ISP7_H__

struct device;
struct mtk_seninf;
struct platform_driver;

#define SENINF_NUM_PORTS 6

extern struct platform_driver mtk_seninf_driver;

struct mtk_seninf *mtk_seninf_get(struct device *consumer);
struct device *mtk_seninf_dev(struct mtk_seninf *seninf);
int mtk_seninf_start(struct mtk_seninf *seninf, unsigned int port,
		     unsigned int width, unsigned int height,
		     unsigned int pixel_mode, unsigned int cammux, u64 link_freq);
void mtk_seninf_stop(struct mtk_seninf *seninf, unsigned int port,
		     unsigned int cammux);

#endif
