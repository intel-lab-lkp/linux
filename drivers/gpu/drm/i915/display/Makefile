# SPDX-License-Identifier: GPL-2.0
# Copyright © 2026 Intel Corporation

# FIXME: Remove this.
subdir-ccflags-y += \
	-I$(srctree)/drivers/gpu/drm/i915/

# FIXME: Remove this.
subdir-ccflags-y += -DI915

# modesetting core code
intel-display-y += \
	hsw_ips.o \
	i9xx_display_sr.o \
	i9xx_plane.o \
	i9xx_wm.o \
	intel_alpm.o \
	intel_atomic.o \
	intel_audio.o \
	intel_bios.o \
	intel_bo.o \
	intel_bw.o \
	intel_casf.o \
	intel_cdclk.o \
	intel_cmtg.o \
	intel_color.o \
	intel_colorop.o \
	intel_color_pipeline.o \
	intel_combo_phy.o \
	intel_connector.o \
	intel_crtc.o \
	intel_crtc_state_dump.o \
	intel_cursor.o \
	intel_dbuf_bw.o \
	intel_de.o \
	intel_display.o \
	intel_display_clock_gating.o \
	intel_display_conversion.o \
	intel_display_driver.o \
	intel_display_irq.o \
	intel_display_params.o \
	intel_display_power.o \
	intel_display_power_map.o \
	intel_display_power_well.o \
	intel_display_reset.o \
	intel_display_rpm.o \
	intel_display_rps.o \
	intel_display_snapshot.o \
	intel_display_utils.o \
	intel_display_wa.o \
	intel_dmc.o \
	intel_dmc_wl.o \
	intel_dpio_phy.o \
	intel_dpll.o \
	intel_dpll_mgr.o \
	intel_dpt.o \
	intel_dram.o \
	intel_drrs.o \
	intel_dsb.o \
	intel_fb.o \
	intel_fbc.o \
	intel_fdi.o \
	intel_fifo_underrun.o \
	intel_flipq.o \
	intel_frontbuffer.o \
	intel_global_state.o \
	intel_hdcp.o \
	intel_hdcp_gsc_message.o \
	intel_hotplug.o \
	intel_hotplug_irq.o \
	intel_hti.o \
	intel_initial_plane.o \
	intel_link_bw.o \
	intel_load_detect.o \
	intel_lpe_audio.o \
	intel_mchbar.o \
	intel_modeset_lock.o \
	intel_modeset_setup.o \
	intel_modeset_verify.o \
	intel_overlay.o \
	intel_parent.o \
	intel_pch.o \
	intel_pch_display.o \
	intel_pch_refclk.o \
	intel_plane.o \
	intel_pmdemand.o \
	intel_psr.o \
	intel_quirks.o \
	intel_rom.o \
	intel_sbi.o \
	intel_sprite.o \
	intel_sprite_uapi.o \
	intel_tc.o \
	intel_vblank.o \
	intel_vga.o \
	intel_wm.o \
	skl_prefill.o \
	skl_scaler.o \
	skl_universal_plane.o \
	skl_watermark.o \
	vlv_clock.o \
	vlv_sideband.o

intel-display-$(CONFIG_ACPI) += \
	intel_acpi.o \
	intel_opregion.o

intel-display-$(CONFIG_DRM_FBDEV_EMULATION) += \
	intel_fbdev.o

intel-display-$(CONFIG_DEBUG_FS) += \
	intel_display_debugfs.o \
	intel_display_debugfs_params.o \
	intel_pipe_crc.o

# modesetting output/encoder code
intel-display-y += \
	dvo_ch7017.o \
	dvo_ch7xxx.o \
	dvo_ivch.o \
	dvo_ns2501.o \
	dvo_sil164.o \
	dvo_tfp410.o \
	g4x_dp.o \
	g4x_hdmi.o \
	icl_dsi.o \
	intel_backlight.o \
	intel_crt.o \
	intel_cx0_phy.o \
	intel_ddi.o \
	intel_ddi_buf_trans.o \
	intel_dip.o \
	intel_display_device.o \
	intel_display_trace.o \
	intel_dkl_phy.o \
	intel_dp.o \
	intel_dp_aux.o \
	intel_dp_aux_backlight.o \
	intel_dp_hdcp.o \
	intel_dp_link_caps.o \
	intel_dp_link_training.o \
	intel_dp_mst.o \
	intel_dp_test.o \
	intel_dsi.o \
	intel_dsi_dcs_backlight.o \
	intel_dsi_vbt.o \
	intel_dvo.o \
	intel_encoder.o \
	intel_gmbus.o \
	intel_hdmi.o \
	intel_lspcon.o \
	intel_lt_phy.o \
	intel_lvds.o \
	intel_panel.o \
	intel_pfit.o \
	intel_pps.o \
	intel_qp_tables.o \
	intel_sdvo.o \
	intel_snps_hdmi_pll.o \
	intel_snps_phy.o \
	intel_tv.o \
	intel_vdsc.o \
	intel_vrr.o \
	vlv_dsi.o \
	vlv_dsi_pll.o

intel-display-$(CONFIG_DRM_INTEL_DISPLAY_DP_TUNNEL) += \
	intel_dp_tunnel.o

intel-display-$(CONFIG_DRM_I915_GVT) += \
	intel_gvt_api.o

obj-$(CONFIG_DRM_INTEL_DISPLAY) += intel-display.o

# FIXME: Use a display Kconfig option for kunit tests
obj-$(CONFIG_DRM_I915_KUNIT_TEST) += tests/
