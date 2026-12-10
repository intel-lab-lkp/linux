// SPDX-License-Identifier: GPL-2.0-only
/*
 * Senary SDCA SoundWire bus helpers (PDE, FU DAPM, SDCA IRQ flush, DisCo MIC).
 */

#include <linux/compiler.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/soundwire/sdw.h>
#include <linux/soundwire/sdw_registers.h>
#include <linux/soundwire/sdw_type.h>

#include <sound/sdca_asoc.h>
#include <sound/sdca_function.h>
#include <sound/sdca_regmap.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>

#include "senary-sdca-sdw-common.h"

static bool senary_sdca_slave_bus_ready(const struct sdw_slave *slave)
{
	enum sdw_slave_status status;

	if (!slave)
		return false;

	status = READ_ONCE(slave->status);
	return status == SDW_SLAVE_ATTACHED || status == SDW_SLAVE_ALERT;
}

const char *senary_sdca_status_str(enum sdw_slave_status status)
{
	switch (status) {
	case SDW_SLAVE_UNATTACHED:
		return "UNATTACHED";
	case SDW_SLAVE_ATTACHED:
		return "ATTACHED";
	case SDW_SLAVE_ALERT:
		return "ALERT";
	case SDW_SLAVE_RESERVED:
		return "RESERVED";
	default:
		return "UNKNOWN";
	}
}
EXPORT_SYMBOL_GPL(senary_sdca_status_str);

bool senary_sdca_disco_omits_mic(const struct sdw_slave *slave,
				  unsigned int mic_func_adr)
{
	int i;

	if (!slave->sdca_data.interface_revision ||
	    !slave->sdca_data.num_functions)
		return false;

	for (i = 0; i < slave->sdca_data.num_functions; i++) {
		const struct sdca_function_desc *desc = &slave->sdca_data.function[i];

		if (desc->adr == mic_func_adr)
			return false;
		switch (desc->type) {
		case SDCA_FUNCTION_TYPE_SMART_MIC:
		case SDCA_FUNCTION_TYPE_SIMPLE_MIC:
			return false;
		default:
			break;
		}
	}
	return true;
}
EXPORT_SYMBOL_GPL(senary_sdca_disco_omits_mic);

void senary_sdca_irq_mask_all(struct sdw_slave *slave)
{
	if (!slave || !senary_sdca_slave_bus_ready(slave))
		return;

	sdw_write_no_pm(slave, SDW_SCP_SDCA_INTMASK1, 0);
	sdw_write_no_pm(slave, SDW_SCP_SDCA_INTMASK2, 0);
	sdw_write_no_pm(slave, SDW_SCP_SDCA_INTMASK3, 0);
	sdw_write_no_pm(slave, SDW_SCP_SDCA_INTMASK4, 0);
}
EXPORT_SYMBOL_GPL(senary_sdca_irq_mask_all);

int senary_sdca_flush_pending_irqs(struct sdw_slave *slave,
				   struct device *dev,
				   const char *log_prefix,
				   unsigned int *scp_stat1,
				   unsigned int *scp_stat2)
{
	int ret, stat = 0;
	int count = 0;
	const int retry = 3;
	unsigned int stat1 = 0;
	unsigned int stat2 = 0;

	if (!slave)
		return 0;

	ret = sdw_read_no_pm(slave, SDW_SCP_SDCA_INT1);
	if (ret < 0)
		return ret;
	if (scp_stat1)
		*scp_stat1 = ret;

	ret = sdw_read_no_pm(slave, SDW_SCP_SDCA_INT2);
	if (ret < 0)
		return ret;
	if (scp_stat2)
		*scp_stat2 = ret;

	do {
		ret = sdw_read_no_pm(slave, SDW_SCP_SDCA_INT1);
		if (ret < 0)
			return ret;
		if (ret & SDW_SCP_SDCA_INTMASK_SDCA_0) {
			ret = sdw_write_no_pm(slave, SDW_SCP_SDCA_INT1,
					      SDW_SCP_SDCA_INTMASK_SDCA_0);
			if (ret < 0)
				return ret;
		}

		ret = sdw_read_no_pm(slave, SDW_SCP_SDCA_INT2);
		if (ret < 0)
			return ret;
		if (ret & SDW_SCP_SDCA_INTMASK_SDCA_8) {
			ret = sdw_write_no_pm(slave, SDW_SCP_SDCA_INT2,
					      SDW_SCP_SDCA_INTMASK_SDCA_8);
			if (ret < 0)
				return ret;
		}

		ret = sdw_read_no_pm(slave, SDW_SCP_SDCA_INT1);
		if (ret < 0)
			return ret;
		stat1 = ret & SDW_SCP_SDCA_INTMASK_SDCA_0;

		ret = sdw_read_no_pm(slave, SDW_SCP_SDCA_INT2);
		if (ret < 0)
			return ret;
		stat2 = ret & SDW_SCP_SDCA_INTMASK_SDCA_8;

		stat = stat1 || stat2;
		count++;
	} while (stat != 0 && count < retry);

	if (stat && dev && log_prefix)
		dev_warn(dev, "%s: SDCA IRQ flush incomplete (stat=%u)\n",
			 log_prefix, stat);

	return stat ? -EBUSY : 0;
}
EXPORT_SYMBOL_GPL(senary_sdca_flush_pending_irqs);

static int senary_sdca_pde_request_ps(struct device *dev, struct regmap *regmap,
			       unsigned int fun, unsigned int ent,
			       unsigned int ps,
			       const struct senary_sdca_pde_ps_cfg *cfg,
			       const char *log_prefix)
{
	const struct sdca_pde_delay delays[] = {
		{ .from_ps = SDCA_PDE_PS0, .to_ps = SDCA_PDE_PS3,
		  .us = cfg->poll_budget_us },
		{ .from_ps = SDCA_PDE_PS3, .to_ps = SDCA_PDE_PS0,
		  .us = cfg->poll_budget_us },
		{ .from_ps = SDCA_PDE_PS1, .to_ps = SDCA_PDE_PS0,
		  .us = cfg->poll_budget_us },
		{ .from_ps = SDCA_PDE_PS2, .to_ps = SDCA_PDE_PS0,
		  .us = cfg->poll_budget_us },
		{ .from_ps = SDCA_PDE_PS0, .to_ps = SDCA_PDE_PS0,
		  .us = cfg->poll_budget_us },
		{ .from_ps = SDCA_PDE_PS3, .to_ps = SDCA_PDE_PS3,
		  .us = cfg->poll_budget_us },
	};
	unsigned int req = SDW_SDCA_CTL(fun, ent, SDCA_CTL_PDE_REQUESTED_PS, 0);
	unsigned int act = SDW_SDCA_CTL(fun, ent, SDCA_CTL_PDE_ACTUAL_PS, 0);
	unsigned int from_ps = cfg->ps_sleep;
	int ret;

	ret = regmap_read(regmap, act, &from_ps);
	if (ret < 0) {
		dev_warn(dev,
			 "%s: PDE fun=%u ent=0x%x ACTUAL_PS read failed (%d)\n",
			 log_prefix, fun, ent, ret);
		from_ps = (ps == cfg->ps_active) ? cfg->ps_sleep : cfg->ps_active;
	} else {
		from_ps &= 0xffu;
	}

	/*
	 * Always write REQUESTED_PS: ACTUAL_PS is volatile while REQUESTED_PS
	 * is cached; skipping when ACTUAL_PS already equals @ps can leave the
	 * cache (and hardware request) at a prior PS3 after PRE_PMD.
	 */
	ret = regmap_write(regmap, req, ps);
	if (ret < 0) {
		dev_warn(dev,
			 "%s: PDE fun=%u ent=0x%x REQUESTED_PS=%u write failed (%d)\n",
			 log_prefix, fun, ent, ps, ret);
		return ret;
	}

	ret = sdca_asoc_pde_poll_actual_ps(regmap, fun, ent,
					   from_ps, ps,
					   delays, ARRAY_SIZE(delays));
	if (ret < 0)
		dev_warn(dev,
			 "%s: PDE fun=%u ent=0x%x ACTUAL_PS poll failed (%d; want %u)\n",
			 log_prefix, fun, ent, ret, ps);
	return ret;
}

int senary_sdca_dapm_pde_event(struct snd_soc_dapm_widget *w,
			       struct snd_kcontrol *kcontrol, int event,
			       unsigned int fun, unsigned int ent,
			       struct regmap *regmap,
			       const struct senary_sdca_pde_ps_cfg *cfg,
			       const char *log_prefix)
{
	struct snd_soc_component *component =
		snd_soc_dapm_to_component(w->dapm);
	struct device *dev = component->dev;
	int ret;

	if (!regmap)
		return -ENODEV;

	switch (event) {
	case SND_SOC_DAPM_POST_PMU:
		ret = senary_sdca_pde_request_ps(dev, regmap, fun, ent,
						 cfg->ps_active, cfg,
						 log_prefix);
		if (ret < 0)
			dev_warn(dev,
				 "%s: DAPM %s PDE fun=%u ent=0x%x -> active failed (%d)\n",
				 log_prefix, w->name, fun, ent, ret);
		break;
	case SND_SOC_DAPM_PRE_PMD:
		ret = senary_sdca_pde_request_ps(dev, regmap, fun, ent,
						 cfg->ps_sleep, cfg,
						 log_prefix);
		if (ret < 0)
			dev_warn(dev,
				 "%s: DAPM %s PDE fun=%u ent=0x%x -> sleep failed (%d)\n",
				 log_prefix, w->name, fun, ent, ret);
		break;
	default:
		return 0;
	}
	return ret;
}
EXPORT_SYMBOL_GPL(senary_sdca_dapm_pde_event);

int senary_sdca_fu_mute_event(struct snd_soc_dapm_widget *w,
			      struct snd_kcontrol *kcontrol, int event,
			      struct regmap *regmap,
			      unsigned int mute_l, unsigned int mute_r,
			      unsigned int vol_l, unsigned int vol_r,
			      unsigned int vol_val, bool unmute_on_pmu,
			      const struct senary_sdca_fu_dapm_cfg *fu,
			      const char *log_prefix)
{
	struct snd_soc_component *component =
		snd_soc_dapm_to_component(w->dapm);
	struct device *dev = component->dev;
	int ret;

	if (!regmap)
		return -ENODEV;

	switch (event) {
	case SND_SOC_DAPM_POST_PMU:
		if (vol_l) {
			ret = regmap_write(regmap, vol_l, vol_val);
			if (ret < 0)
				dev_warn(dev, "%s: DAPM %s vol(L) failed (%d)\n",
					 log_prefix, w->name, ret);
		}
		if (vol_r) {
			ret = regmap_write(regmap, vol_r, vol_val);
			if (ret < 0)
				dev_warn(dev, "%s: DAPM %s vol(R) failed (%d)\n",
					 log_prefix, w->name, ret);
		}
		if (unmute_on_pmu) {
			ret = regmap_write(regmap, mute_l, 0);
			if (ret < 0)
				dev_warn(dev, "%s: DAPM %s unmute(L) failed (%d)\n",
					 log_prefix, w->name, ret);
			if (mute_r) {
				ret = regmap_write(regmap, mute_r, 0);
				if (ret < 0)
					dev_warn(dev,
						 "%s: DAPM %s unmute(R) failed (%d)\n",
						 log_prefix, w->name, ret);
			}
		}
		break;
	case SND_SOC_DAPM_PRE_PMD:
		ret = regmap_write(regmap, mute_l, fu->mute_on);
		if (ret < 0)
			dev_warn(dev, "%s: DAPM %s mute(L) failed (%d)\n",
				 log_prefix, w->name, ret);
		if (mute_r) {
			ret = regmap_write(regmap, mute_r, fu->mute_on);
			if (ret < 0)
				dev_warn(dev, "%s: DAPM %s mute(R) failed (%d)\n",
					 log_prefix, w->name, ret);
		}
		usleep_range(fu->route_after_mute_min_us,
			     fu->route_after_mute_max_us);
		break;
	default:
		break;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(senary_sdca_fu_mute_event);

int senary_sdca_write_init_table(struct device *dev, struct regmap *regmap,
				 struct sdca_function_data *fn,
				 const char *label, const char *log_prefix)
{
	int ret;

	if (!fn || !fn->num_init_table)
		return -ENOENT;

	ret = sdca_regmap_write_init(dev, regmap, fn);
	if (ret < 0) {
		dev_warn(dev,
			 "%s: %s function-initialization-table write failed (%d)\n",
			 log_prefix, label, ret);
		return ret;
	}

	dev_dbg(dev, "%s: applied %s function-initialization-table (%d writes)\n",
		log_prefix, label, fn->num_init_table);
	return 0;
}
EXPORT_SYMBOL_GPL(senary_sdca_write_init_table);

int senary_sdca_regmap_resume(struct device *dev, struct sdw_slave *slave,
			      struct regmap *regmap, bool first_hw_init,
			      unsigned int probe_timeout_ms,
			      const char *log_prefix)
{
	int ret;

	if (!first_hw_init)
		return 0;

	dev_dbg(dev, "%s: resume: unattach_request=%u status=%s\n",
		log_prefix, slave->unattach_request,
		senary_sdca_status_str(slave->status));

	/*
	 * Always wait for bus re-init (rt722-sdca pattern): handles
	 * UNATTACHED without unattach_request after sync-loss / peripheral reset.
	 */
	ret = sdw_slave_wait_for_init(slave, probe_timeout_ms);
	if (ret)
		return ret;

	regcache_cache_only(regmap, false);

	ret = regcache_sync(regmap);
	if (ret < 0) {
		regcache_cache_only(regmap, true);
		regcache_mark_dirty(regmap);
		return ret;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(senary_sdca_regmap_resume);

MODULE_DESCRIPTION("Senary SDCA SoundWire codec common helpers");
MODULE_AUTHOR("Senary Semiconductor Corp.");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("SND_SOC_SDCA");