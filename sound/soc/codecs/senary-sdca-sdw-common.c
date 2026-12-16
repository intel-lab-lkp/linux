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

/**
 * senary_sdca_status_str - Human-readable SoundWire slave status
 * @status: Slave state from &struct sdw_slave.status
 *
 * Return: Static string for logging (never %NULL).
 */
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

/**
 * senary_sdca_disco_omits_mic - DisCo has no MIC-array style function
 * @slave: SoundWire slave with parsed SDCA DisCo
 * @mic_func_adr: Function number the driver uses for the on-chip mic array
 *
 * Return: %true when DisCo is present and lists no smart/simple mic nor @mic_func_adr.
 */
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

/**
 * senary_sdca_irq_mask_all - Mask all SDCA SCP interrupt sources
 * @slave: SoundWire slave
 *
 * Writes are skipped unless the slave is ATTACHED or ALERT (bus ready).
 * sdw_*_no_pm() only bypasses runtime PM; transfers still use sdw_transfer()
 * and take &sdw_bus.msg_lock. May sleep; do not call from atomic context.
 *
 * Return: 1 if INTMASK1..4 were cleared, 0 if skipped, or a negative errno
 * from sdw_write_no_pm().
 */
int senary_sdca_irq_mask_all(struct sdw_slave *slave)
{
	int ret;

	if (!slave || !senary_sdca_slave_bus_ready(slave))
		return 0;

	ret = sdw_write_no_pm(slave, SDW_SCP_SDCA_INTMASK1, 0);
	if (ret < 0)
		return ret;
	ret = sdw_write_no_pm(slave, SDW_SCP_SDCA_INTMASK2, 0);
	if (ret < 0)
		return ret;
	ret = sdw_write_no_pm(slave, SDW_SCP_SDCA_INTMASK3, 0);
	if (ret < 0)
		return ret;
	ret = sdw_write_no_pm(slave, SDW_SCP_SDCA_INTMASK4, 0);
	if (ret < 0)
		return ret;

	return 1;
}
EXPORT_SYMBOL_GPL(senary_sdca_irq_mask_all);

/**
 * senary_sdca_flush_pending_irqs - Clear pending SDCA INT1/INT2 latch bits
 * @dev: Codec device for warnings (may be %NULL)
 * @slave: SoundWire slave
 * @log_prefix: Short driver tag for dev_warn (may be %NULL)
 * @scp_stat1: Optional output for first INT1 read
 * @scp_stat2: Optional output for first INT2 read
 *
 * sdw_*_no_pm() only bypasses runtime PM; transfers still use sdw_transfer()
 * and take &sdw_bus.msg_lock. May sleep; do not call from atomic context.
 *
 * Return: 0 on success, %-EBUSY if status bits remain after retries, or a
 * negative errno from SoundWire read/write.
 */
int senary_sdca_flush_pending_irqs(struct device *dev,
				   struct sdw_slave *slave,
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
	struct sdca_pde_delay delay;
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

	/*
	 * sdca_asoc_pde_poll_actual_ps() matches (from_ps, to_ps) exactly; use
	 * one entry for this transition so any cfg->ps_active/ps_sleep pair works.
	 */
	delay.from_ps = from_ps;
	delay.to_ps = ps;
	delay.us = cfg->poll_budget_us;

	ret = sdca_asoc_pde_poll_actual_ps(regmap, fun, ent,
					   from_ps, ps,
					   &delay, 1);
	if (ret < 0)
		dev_warn(dev,
			 "%s: PDE fun=%u ent=0x%x ACTUAL_PS poll failed (%d; want %u)\n",
			 log_prefix, fun, ent, ret, ps);
	return ret;
}

/**
 * senary_sdca_dapm_pde_event - DAPM supply handler for SDCA PDE power states
 * @w: DAPM widget (for name logging)
 * @event: DAPM event (%SND_SOC_DAPM_POST_PMU or %SND_SOC_DAPM_PRE_PMD)
 * @regmap: Codec SDCA register map
 * @fun: SDCA function number
 * @ent: PDE entity number
 * @cfg: Active/sleep PS values and poll budget
 * @log_prefix: Short driver tag for dev_warn
 *
 * Codec drivers wrap this in a widget callback that matches the DAPM prototype.
 * May sleep when polling ACTUAL_PS. Context: DAPM widget event with
 * &snd_soc_card.dapm_mutex held (see dapm_power_widgets()), not &snd_soc_card.mutex.
 *
 * Return: 0, or the last negative errno from PDE programming on handled events.
 */
int senary_sdca_dapm_pde_event(struct snd_soc_dapm_widget *w, int event,
			       struct regmap *regmap,
			       unsigned int fun, unsigned int ent,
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

/**
 * senary_sdca_fu_mute_event - DAPM widget handler for FU mute/volume sequencing
 * @w: DAPM widget (for name logging)
 * @event: DAPM event (%SND_SOC_DAPM_POST_PMU or %SND_SOC_DAPM_PRE_PMD)
 * @regmap: Codec SDCA register map
 * @regs: Mute/volume register addresses and POST_PMU volume value
 * @unmute_on_pmu: When %true, clear mute registers on POST_PMU after volume
 * @fu: PRE_PMD mute value and route delay after mute
 * @log_prefix: Short driver tag for dev_warn
 *
 * Zero @regs->mute_r or volume fields skip the corresponding writes.
 * regmap_write() failures on POST_PMU/PRE_PMD are logged with dev_warn and
 * otherwise ignored (return is still 0 for handled events).
 *
 * May sleep: regmap_write() on a SoundWire regmap takes bus->msg_lock via
 * sdw_transfer() on POST_PMU and PRE_PMD; PRE_PMD also uses usleep_range().
 * Context: DAPM widget event
 * with &snd_soc_card.dapm_mutex held (see dapm_power_widgets()), not
 * &snd_soc_card.mutex.
 *
 * Return: 0 on success or unhandled events, %-ENODEV if @regmap, @regs, or
 * @fu is %NULL.
 */
int senary_sdca_fu_mute_event(struct snd_soc_dapm_widget *w, int event,
			      struct regmap *regmap,
			      const struct senary_sdca_fu_mute_regs *regs,
			      bool unmute_on_pmu,
			      const struct senary_sdca_fu_dapm_cfg *fu,
			      const char *log_prefix)
{
	struct snd_soc_component *component =
		snd_soc_dapm_to_component(w->dapm);
	struct device *dev = component->dev;
	int ret;

	if (!regmap || !regs || !fu)
		return -ENODEV;

	switch (event) {
	case SND_SOC_DAPM_POST_PMU:
		if (regs->vol_l) {
			ret = regmap_write(regmap, regs->vol_l, regs->vol_val);
			if (ret < 0)
				dev_warn(dev, "%s: DAPM %s vol(L) failed (%d)\n",
					 log_prefix, w->name, ret);
		}
		if (regs->vol_r) {
			ret = regmap_write(regmap, regs->vol_r, regs->vol_val);
			if (ret < 0)
				dev_warn(dev, "%s: DAPM %s vol(R) failed (%d)\n",
					 log_prefix, w->name, ret);
		}
		if (unmute_on_pmu) {
			ret = regmap_write(regmap, regs->mute_l, 0);
			if (ret < 0)
				dev_warn(dev, "%s: DAPM %s unmute(L) failed (%d)\n",
					 log_prefix, w->name, ret);
			if (regs->mute_r) {
				ret = regmap_write(regmap, regs->mute_r, 0);
				if (ret < 0)
					dev_warn(dev,
						 "%s: DAPM %s unmute(R) failed (%d)\n",
						 log_prefix, w->name, ret);
			}
		}
		break;
	case SND_SOC_DAPM_PRE_PMD:
		ret = regmap_write(regmap, regs->mute_l, fu->mute_on);
		if (ret < 0)
			dev_warn(dev, "%s: DAPM %s mute(L) failed (%d)\n",
				 log_prefix, w->name, ret);
		if (regs->mute_r) {
			ret = regmap_write(regmap, regs->mute_r, fu->mute_on);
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

/**
 * senary_sdca_write_init_table - Apply ACPI/DisCo function initialization table
 * @dev: Codec device
 * @regmap: Codec SDCA register map
 * @fn: Per-function data including init table entries
 * @label: Human-readable function name for logs
 * @log_prefix: Short driver tag for dev_warn/dev_dbg
 *
 * Return: 0 on success, %-ENOENT if @fn has no table, or a negative errno from
 * sdca_regmap_write_init().
 */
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

/**
 * senary_sdca_regmap_resume - Restore regmap after first post-probe resume
 * @dev: Codec device
 * @slave: SoundWire slave
 * @regmap: Codec SDCA register map
 * @first_hw_init: When %false, no-op (driver has not finished initial io_init).
 * When %true, the driver has completed at least one successful hardware setup
 * (e.g. SN624x sets this at the end of io_init); run wait_for_init and
 * regcache_sync on each PM resume while it remains true.
 * @probe_timeout_ms: Timeout for sdw_slave_wait_for_init()
 * @log_prefix: Short driver tag for dev_dbg
 *
 * When @first_hw_init is %false, returns immediately. Otherwise waits for slave
 * re-init, leaves cache-only mode, and syncs the regcache. On sync failure
 * cache-only is restored and the cache is marked dirty.
 *
 * May sleep. Typically called from the codec driver's .resume() PM callback.
 *
 * Return: 0, or a negative errno from wait_for_init() or regcache_sync().
 */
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
