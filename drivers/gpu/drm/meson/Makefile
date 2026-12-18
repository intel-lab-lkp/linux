# SPDX-License-Identifier: GPL-2.0-only

ccflags-y += -I$(src)

meson-drm-y := meson_drv.o meson_plane.o meson_crtc.o meson_encoder_cvbs.o
meson-drm-y += meson_viu.o meson_vpp.o meson_venc.o meson_vclk.o meson_overlay.o
meson-drm-y += meson_rdma.o
meson-drm-y += meson_pipeline.o meson_vpu_data.o
meson-drm-y += blocks/meson_osd_mif.o blocks/meson_osd_afbc.o
meson-drm-y += blocks/meson_osd_scaler.o blocks/meson_osd_blend.o
meson-drm-y += blocks/meson_video_mif.o blocks/meson_video_afbc.o
meson-drm-y += blocks/meson_video_scaler.o blocks/meson_vpp_blend.o
meson-drm-y += meson_encoder_hdmi.o meson_encoder_dsi.o

obj-$(CONFIG_DRM_MESON) += meson-drm.o
obj-$(CONFIG_DRM_MESON_DW_HDMI) += meson_dw_hdmi.o
obj-$(CONFIG_DRM_MESON_DW_MIPI_DSI) += meson_dw_mipi_dsi.o
