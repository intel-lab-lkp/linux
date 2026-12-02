/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Senary SDCA SoundWire helpers shared by Senary codec drivers.
 * Used by SN622x today; SN624x may adopt the same helpers in a follow-up series.
 */
#ifndef __SENARY_SDCA_SDW_COMMON_H__
#define __SENARY_SDCA_SDW_COMMON_H__

#include <linux/device.h>
#include <linux/soundwire/sdw.h>
#include <sound/sdca.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>

struct regmap;
struct sdca_function_data;

struct senary_sdca_pde_ps_cfg {
	unsigned int ps_active;
	unsigned int ps_sleep;
	unsigned int poll_budget_us;
};

struct senary_sdca_fu_dapm_cfg {
	unsigned int mute_on;
	unsigned int route_after_mute_min_us;
	unsigned int route_after_mute_max_us;
};

bool senary_sdca_slave_attached(const struct sdw_slave *slave);
bool senary_sdca_slave_bus_ready(const struct sdw_slave *slave);
const char *senary_sdca_status_str(enum sdw_slave_status status);

bool senary_sdca_disco_omits_mic(const struct sdw_slave *slave,
				  unsigned int mic_func_adr);

void senary_sdca_irq_mask_all(struct sdw_slave *slave);

int senary_sdca_flush_pending_irqs(struct sdw_slave *slave,
				   struct device *dev,
				   const char *log_prefix,
				   unsigned int *scp_stat1,
				   unsigned int *scp_stat2);

int senary_sdca_pde_request_ps(struct device *dev, struct regmap *regmap,
			       unsigned int fun, unsigned int ent,
			       unsigned int ps,
			       const struct senary_sdca_pde_ps_cfg *cfg,
			       const char *log_prefix);

int senary_sdca_dapm_pde_event(struct snd_soc_dapm_widget *w,
			       struct snd_kcontrol *kcontrol, int event,
			       unsigned int fun, unsigned int ent,
			       struct regmap *regmap,
			       const struct senary_sdca_pde_ps_cfg *cfg,
			       const char *log_prefix);

int senary_sdca_fu_mute_event(struct snd_soc_dapm_widget *w,
			      struct snd_kcontrol *kcontrol, int event,
			      struct regmap *regmap,
			      unsigned int mute_l, unsigned int mute_r,
			      unsigned int vol_l, unsigned int vol_r,
			      unsigned int vol_val, bool unmute_on_pmu,
			      const struct senary_sdca_fu_dapm_cfg *fu,
			      const char *log_prefix);

int senary_sdca_write_init_table(struct device *dev, struct regmap *regmap,
				 struct sdca_function_data *fn,
				 const char *label, const char *log_prefix);

void senary_sdca_pm_recover(struct device *dev, const char *log_prefix);

int senary_sdca_regmap_resume(struct device *dev, struct sdw_slave *slave,
			      struct regmap *regmap, bool first_hw_init,
			      unsigned int probe_timeout_ms,
			      const char *log_prefix);

#endif /* __SENARY_SDCA_SDW_COMMON_H__ */