// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2018, The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * OSM hardware initial programming
 * Copyright (C) 2020, AngeloGioacchino Del Regno
 *                     <angelogioacchino.delregno@somainline.org>
 *
 * The Operating State Manager (OSM) of MSM8998, SDM630 and SDM660 is not
 * programmed by the boot firmware: build its lookup table from the CPU OPP
 * tables and the CPRh corners, and program its sequencer, PLL overrides and
 * the Adaptive Clock Distribution before using it for CPU DVFS.
 */

#include <linux/bitfield.h>
#include <linux/clk-provider.h>
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/init.h>
#include <linux/interconnect.h>
#include <linux/iopoll.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_opp.h>
#include <linux/slab.h>
#include <linux/units.h>
#include <soc/qcom/cpr.h>

#define OSM_NUM_DOMAINS			2

#define LUT_MAX_ENTRIES			40U
#define LUT_ROW_SIZE			32
#define LUT_SRC				GENMASK(27, 26)
#define LUT_PLL_DIV			GENMASK(25, 24)
#define LUT_L_VAL			GENMASK(7, 0)
#define LUT_CORE_COUNT			GENMASK(18, 16)
#define LUT_VOLT_VC			GENMASK(21, 16)
#define LUT_VOLT			GENMASK(11, 0)
#define OSM_BOOT_TIME_US		5
#define OSM_PLL_MIN_LVAL		43

/*
 * Frequency domain registers. CC = Core Count, PS = Power-Save,
 * VC = Virtual Corner, LLM = Limits Load Management,
 * DCVS = Dynamic Clock and Voltage Scaling.
 */
#define REG_ENABLE			0x4
#define REG_CC_ZERO_BEHAV		0xc
#define REG_SPM_CC_HYST			0x1c
#define REG_SPM_CC_DCVS_DIS		0x20
#define REG_SPM_CORE_RET_MAP		0x24
#define REG_LLM_FREQ_VOTE_HYST		0x2c
#define REG_LLM_VOLT_VOTE_HYST		0x30
#define REG_LLM_INTF_DCVS_DIS		0x34
#define REG_SEQ1			0x48
#define REG_PDN_FSM_CTRL		0x70
#define REG_CC_BOOST_TIMER		0x74
#define REG_DCVS_BOOST_TIMER		0x84
#define REG_PS_BOOST_TIMER		0x94
#define REG_BOOST_SYNC_DELAY		0xa0
#define REG_DROOP_CTRL			0xa4
#define REG_DROOP_RELEASE_CTRL		0xa8
#define REG_DROOP_UNSTALL_CTRL		0xac
#define REG_DROOP_WAIT_RELEASE_CTRL	0xb0
#define REG_DROOP_TIMER_CTRL		0xb8
#define REG_DROOP_SYNC_DELAY		0xbc
#define REG_PLL_OVERRIDE		0xc0
#define REG_INDEX			0x150
#define REG_FREQ_LUT			0x154
#define REG_VOLT_LUT			0x158
#define REG_OVERRIDE_LUT		0x15c
#define REG_SPARE_LUT			0x164
#define REG_SEQUENCER			0x300
#define REG_CYCLE_COUNTER		0xf00
#define REG_PERF_STATE			0xf10

/* Adaptive Clock Distribution registers */
#define ACD_CTRL			0x4
#define ACD_TL_DELAY			0x8
#define ACD_SOFTSTART			0x28
#define ACD_EXT_INTF			0x30
#define ACD_DCVS_SW			0x34
#define ACD_GFMUX_CFG			0x3c
#define ACD_AUTOXFER_CFG		0x80
#define ACD_AUTOXFER			0x84
#define ACD_AUTOXFER_CTL		0x88
#define ACD_AUTOXFER_STS		0x8c
#define ACD_WRITE_CTL			0x90
#define ACD_WRITE_STS			0x94

/* OSM core clock RCG: 200 MHz from the 300 MHz LMh source divided by 1.5 */
#define OSM_RCG_CMD			0x0
#define OSM_RCG_CMD_UPDATE		BIT(0)
#define OSM_RCG_CFG			0x4
#define OSM_RCG_CFG_200MHZ		(FIELD_PREP(GENMASK(10, 8), 1) | \
					 FIELD_PREP(GENMASK(4, 0), 2))

#define CYCLE_COUNTER_CLK_RATIO		GENMASK(5, 1)
#define OSM_XO_RATIO_VAL		(10 - 1)
#define CYCLE_COUNTER_USE_XO_EDGE	BIT(8)

/* FSM Boost Control */
#define CC_BOOST_EN			BIT(0)
#define PS_BOOST_EN			BIT(1)
#define DCVS_BOOST_EN			BIT(2)
#define BOOST_TIMER_REG_HI		GENMASK(31, 16)
#define BOOST_TIMER_REG_LO		GENMASK(15, 0)

#define PLL_WAIT_LOCK_TIME_NS		2000
#define SAFE_FREQ_WAIT_NS		1000
#define DEXT_DECREMENT_WAIT_NS		200

#define BOOST_SYNC_DELAY		5

#define HYSTERESIS_UP_MASK		GENMASK(31, 16)
#define HYSTERESIS_DN_MASK		GENMASK(15, 0)
#define HYSTERESIS_CC_NS		200
#define HYSTERESIS_LLM_NS		65535

/* FSM Droop Control */
#define PC_RET_EXIT_DROOP_EN		BIT(3)
#define WFX_DROOP_EN			BIT(4)
#define DCVS_DROOP_EN			BIT(5)
#define DROOP_TIMER1			GENMASK(31, 16)
#define DROOP_TIMER0			GENMASK(15, 0)
#define DROOP_CTRL_VAL			(BIT(3) | BIT(17) | BIT(31))
#define DROOP_TIMER_NS			100
#define DROOP_WAIT_RELEASE_TIMER_NS	50
#define DROOP_RELEASE_TIMER_NS		1

/* PLL Override Control */
#define PLL_OVERRIDE_DROOP_EN		BIT(0)

/* Sequencer */
#define SEQ_APM_THRESH_VC		15
#define SEQ_APM_THRESH_PREVC		31
#define SEQ_MEM_ACC_LVAL		32
#define SEQ_MEM_ACC_0			55
#define SEQ_APM_CROSSOVER_VC		72
#define SEQ_APM_PARAM			76
#define SEQ_MEM_ACC_CROSSOVER_VC	88
#define SEQ_MEM_ACC_MAX_LEVELS		4
#define SEQ_VC_NONE			0xff

/* ACD */
#define ACD_WRITE_CTL_UPDATE_EN		BIT(0)
#define ACD_WRITE_CTL_SELECT_SHIFT	1

/**
 * struct qcom_osm_acd_cfg - Adaptive Clock Distribution configuration
 * @tl_delay:  Tunable-Length Delay (TLD) value
 * @ctrl:      Control Register (CR) value
 * @softstart: Soft Start Control Register (SSCR) value
 * @ext_intf0: Initial external interface configuration value
 * @ext_intf1: Final external interface configuration value
 * @auto_xfer: Auto-register Transfer Control value
 */
struct qcom_osm_acd_cfg {
	u32 tl_delay;
	u32 ctrl;
	u32 softstart;
	u32 ext_intf0;
	u32 ext_intf1;
	u32 auto_xfer;
};

/**
 * struct qcom_osm_params - Operating State Manager (OSM) Parameters
 *
 * @volt_lut_val: Value composed of: virtual corner (vc) and voltage in mV.
 * @freq_lut_val: Value composed of: core count, clock source and output
 *                frequency in MHz.
 * @override_val: PLL parameters that the OSM uses to override the previous
 *                setting coming from the bootloader, or when uninitialized.
 * @spare_val:    Spare register, used by both this driver and the OSM HW
 *                to identify MEM-ACC levels in relation to virtual corners.
 *
 * This structure holds the parameters to write to the OSM registers for
 * one "Virtual Corner" (VC), or one Performance State (p-state).
 */
struct qcom_osm_params {
	u32 volt_lut_val;
	u32 freq_lut_val;
	u32 override_val;
	u32 spare_val;
};

/**
 * struct qcom_osm_lut - Lookup Table of one frequency domain
 * @rows:     Parameters of each Virtual Corner
 * @num_rows: Number of Virtual Corners
 * @apm_vc:   First Virtual Corner at the APM threshold, or -1
 * @acc_vc:   First Virtual Corner at the MEM-ACC threshold, or -1
 */
struct qcom_osm_lut {
	struct qcom_osm_params rows[LUT_MAX_ENTRIES];
	int num_rows;
	int apm_vc;
	int acc_vc;
};

/* Only the PLL band boundaries do not follow from the frequency */
#define OSM_PLL_OVERRIDE_REF		24000000
#define OSM_PLL_OVERRIDE_MIN_LVAL	32

static const unsigned long msm8998_osm_pll_bands[] = {
	 422400000,  652800000,  883200000, 1056000000, 1267200000,
	1478400000, 1670400000, 1881600000, 2112000000,
};

/**
 * struct qcom_osm_freq - OSM PLL override of one frequency
 * @freq:     CPU frequency in Hz
 * @override: OSM PLL override value
 */
struct qcom_osm_freq {
	unsigned long freq;
	u32 override;
};

/* The SDM630/SDM660 override values follow no rule */
static const struct qcom_osm_freq sdm660_osm_freqs[] = {
	{  300000000, 0x01200020 },
	{  614400000, 0x03200020 },
	{  633600000, 0x03200020 },
	{  787200000, 0x04200020 },
	{  883200000, 0x04250025 },
	{  902400000, 0x04260026 },
	{ 1094400000, 0x052e002e },
	{ 1113600000, 0x052e002e },
	{ 1344000000, 0x07380038 },
	{ 1382400000, 0x07390039 },
	{ 1401600000, 0x073a003a },
	{ 1516800000, 0x073f003f },
	{ 1536000000, 0x08400040 },
	{ 1612800000, 0x09430043 },
	{ 1670400000, 0x08450045 },
	{ 1728000000, 0x09480048 },
	{ 1747200000, 0x09480048 },
	{ 1804800000, 0x094b004b },
	{ 1843200000, 0x094c004c },
	{ 1881600000, 0x094e004e },
	{ 1958400000, 0x0a510051 },
	{ 2016000000, 0x0a540054 },
	{ 2150400000, 0x0b590059 },
	{ 2208000000, 0x0b5c005c },
	{ 2380800000, 0x0c630063 },
	{ 2457600000, 0x0c660066 },
	{ 2515200000, 0x0d680068 },
};

/**
 * struct qcom_osm_soc_data - SoC specific OSM data
 * @osm_freqs:     OSM PLL programming per frequency, computed if NULL
 * @num_osm_freqs: Number of entries in @osm_freqs
 * @memacc:        The two frequencies of each domain at which the memory
 *                 accelerator level steps up, the same for every speed bin
 * @acd:           Adaptive Clock Distribution configuration, if used
 * @pc_override:   Run frequency index 0 while a cluster is power collapsed
 */
struct qcom_osm_soc_data {
	const struct qcom_osm_freq *osm_freqs;
	size_t num_osm_freqs;
	unsigned long memacc[OSM_NUM_DOMAINS][2];
	const struct qcom_osm_acd_cfg *acd;
	bool pc_override;
};

struct qcom_osm_data {
	void __iomem *base;
	struct cpufreq_policy *policy;
	struct clk_hw cpu_clk;
};

static struct {
	struct platform_device *pdev;
	struct qcom_osm_data data[OSM_NUM_DOMAINS];
	const struct qcom_osm_soc_data *soc_data;
} qcom_osm;

static const char * const cprh_genpd_names[] = { "perf" };
static unsigned long cpu_hw_rate, xo_rate;

/**
 * qcom_osm_pll() - Get the OSM PLL override of a frequency
 * @freq:     CPU frequency in Hz
 * @override: Returns the value the OSM applies to the PLL for this frequency
 *
 * Returns: Zero for success, -EINVAL if the frequency is not supported.
 */
static int qcom_osm_pll(unsigned long freq, u32 *override)
{
	const struct qcom_osm_soc_data *soc_data = qcom_osm.soc_data;
	u32 pll_lval, band;
	size_t i;

	if (soc_data->osm_freqs) {
		for (i = 0; i < soc_data->num_osm_freqs; i++) {
			if (soc_data->osm_freqs[i].freq != freq)
				continue;

			*override = soc_data->osm_freqs[i].override;
			return 0;
		}

		return -EINVAL;
	}

	pll_lval = max_t(u32, OSM_PLL_OVERRIDE_MIN_LVAL,
			 DIV_ROUND_CLOSEST(freq, OSM_PLL_OVERRIDE_REF));

	for (band = 0; band < ARRAY_SIZE(msm8998_osm_pll_bands); band++)
		if (freq < msm8998_osm_pll_bands[band])
			break;

	*override = ((band + 1) << 24) | (pll_lval << 16) | pll_lval;

	return 0;
}

/**
 * qcom_osm_spare() - Compute the OSM spare value
 * @index: Frequency domain index
 * @freq:  CPU frequency in Hz
 *
 * Returns: The memory accelerator level for this frequency.
 */
static u32 qcom_osm_spare(int index, unsigned long freq)
{
	const unsigned long *step = qcom_osm.soc_data->memacc[index];

	if (freq >= step[1])
		return 3;
	if (freq >= step[0])
		return 2;

	return 1;
}

/**
 * qcom_osm_set_bw() - Set interconnect bandwidth
 * @policy:   CPUFreq policy structure
 * @freq_khz: CPU Frequency in KHz
 *
 * Returns: Zero for success, otherwise negative value on errors
 */
static int qcom_osm_set_bw(struct cpufreq_policy *policy, unsigned long freq_khz)
{
	unsigned long freq_hz = freq_khz * 1000;
	struct dev_pm_opp *opp;
	struct device *dev;
	int ret;

	dev = get_cpu_device(policy->cpu);
	if (!dev)
		return -ENODEV;

	opp = dev_pm_opp_find_freq_exact(dev, freq_hz, true);
	if (IS_ERR(opp))
		return PTR_ERR(opp);

	ret = dev_pm_opp_set_opp(dev, opp);
	dev_pm_opp_put(opp);
	return ret;
}

/**
 * qcom_osm_update_opp() - Update CPU OPP tables
 * @cpu_dev:  CPU device
 * @freq_khz: CPU Frequency for OPP entry in KHz
 * @volt:     CPU Voltage for OPP entry in microvolts
 *
 * The CPU frequencies and voltages are being read from the Operating
 * State Manager (OSM) and the related OPPs, read from DT, need to be
 * updated to reflect what the hardware will set for each p-state.
 *
 * Returns: Zero for success, otherwise negative value on errors
 */
static int qcom_osm_update_opp(struct device *cpu_dev, unsigned long freq_khz,
			       unsigned long volt)
{
	unsigned long freq_hz = freq_khz * 1000;
	int ret;

	ret = dev_pm_opp_adjust_voltage(cpu_dev, freq_hz, volt, volt, volt);
	if (ret) {
		dev_err(cpu_dev, "Voltage update failed freq=%ld\n", freq_khz);
		return ret;
	}

	return dev_pm_opp_enable(cpu_dev, freq_hz);
}

/**
 * qcom_osm_target_index() - Set frequency/voltage
 * @policy:   CPUFreq policy structure
 * @index:    Performance state index to be set
 *
 * This function sends a request to the Operating State Manager
 * to set a Performance State index, so, to set frequency and
 * voltage for the target CPU/cluster.
 *
 * Returns: Always zero
 */
static int qcom_osm_target_index(struct cpufreq_policy *policy, unsigned int index)
{
	struct qcom_osm_data *data = policy->driver_data;
	unsigned long freq = policy->freq_table[index].frequency;

	writel_relaxed(index, data->base + REG_PERF_STATE);
	qcom_osm_set_bw(policy, freq);

	return 0;
}

/* Get the frequency requested by the cpufreq core for the CPU */
static unsigned int qcom_osm_get_freq(struct cpufreq_policy *policy)
{
	struct qcom_osm_data *data;
	unsigned int index;

	if (!policy)
		return 0;

	data = policy->driver_data;

	index = readl_relaxed(data->base + REG_PERF_STATE);
	index = min(index, LUT_MAX_ENTRIES - 1);

	return policy->freq_table[index].frequency;
}

static unsigned int qcom_osm_get(unsigned int cpu)
{
	return qcom_osm_get_freq(cpufreq_cpu_get_raw(cpu));
}

/**
 * qcom_osm_boost_setup() - Sets up OSM boost timer registers
 * @timer0_addr: Start of boost timer0 register group
 */
static void qcom_osm_boost_setup(void __iomem *timer0_addr)
{
	u32 val;

	/* timer_reg0 */
	val = FIELD_PREP(BOOST_TIMER_REG_LO, PLL_WAIT_LOCK_TIME_NS);
	val |= FIELD_PREP(BOOST_TIMER_REG_HI, SAFE_FREQ_WAIT_NS);
	writel(val, timer0_addr);

	/* timer_reg1 */
	val = FIELD_PREP(BOOST_TIMER_REG_LO, PLL_WAIT_LOCK_TIME_NS);
	val |= FIELD_PREP(BOOST_TIMER_REG_HI, PLL_WAIT_LOCK_TIME_NS);
	writel(val, timer0_addr + 4);

	/* timer_reg2 */
	val = FIELD_PREP(BOOST_TIMER_REG_LO, DEXT_DECREMENT_WAIT_NS);
	writel(val, timer0_addr + 8);
}

static void qcom_osm_put_supported_hw(void *token)
{
	dev_pm_opp_put_supported_hw((long)token);
}

static void qcom_osm_detach_pds(void *pd_list)
{
	dev_pm_domain_detach_list(pd_list);
}

static void qcom_osm_remove_opps(void *cpu_dev)
{
	dev_pm_opp_of_remove_table(cpu_dev);
}

/**
 * qcom_osm_set_supported_hw() - Restrict the OPPs to the fused speed bin
 * @cpu_dev:  CPU device to filter the OPP table of
 *
 * The OSM LUT is programmed from the OPP table, and the set of usable
 * frequencies depends on the speed bin fused into the part. Read the speed
 * bin and let the OPP core drop the OPPs which this part does not support.
 *
 * Returns: Zero for success, otherwise negative value on errors.
 */
static int qcom_osm_set_supported_hw(struct device *cpu_dev)
{
	struct platform_device *pdev = qcom_osm.pdev;
	struct device *dev = &pdev->dev;
	u32 versions, speed_bin;
	int ret;

	ret = nvmem_cell_read_variable_le_u32(dev, "speed_bin", &speed_bin);
	if (ret == -ENOENT)
		return 0;
	if (ret)
		return dev_err_probe(dev, ret, "Couldn't read the speed bin\n");

	if (speed_bin >= BITS_PER_TYPE(versions))
		return dev_err_probe(dev, -ERANGE, "Speed bin %u out of range\n",
				     speed_bin);

	versions = BIT(speed_bin);
	dev_dbg(dev, "speed bin %u, supported-hw mask %#x\n", speed_bin, versions);

	ret = dev_pm_opp_set_supported_hw(cpu_dev, &versions, 1);
	if (ret < 0)
		return ret;

	return devm_add_action_or_reset(dev, qcom_osm_put_supported_hw, (void *)(long)ret);
}

/**
 * qcom_osm_init_opps() - Set up the OPP table of a frequency domain
 * @cpu_dev:  First CPU device of the frequency domain
 * @cpr_data: Filled in with the CPR data of the domain
 *
 * Attach the CPU to its CPRh power domain and add its OPP table, with the
 * corner voltages filled in by the CPR driver.
 *
 * Returns: Zero for success, otherwise negative value on errors.
 */
static int qcom_osm_init_opps(struct device *cpu_dev,
			      struct cpr_ext_data *cpr_data)
{
	static const struct dev_pm_domain_attach_data cprh_pd_data = {
		.pd_names = cprh_genpd_names,
		.num_pd_names = ARRAY_SIZE(cprh_genpd_names),
		.pd_flags = PD_FLAG_REQUIRED_OPP,
	};
	struct device *dev = &qcom_osm.pdev->dev;
	struct dev_pm_domain_list *pd_list = NULL;
	int ret;

	ret = qcom_osm_set_supported_hw(cpu_dev);
	if (ret)
		return ret;

	ret = dev_pm_domain_attach_list(cpu_dev, &cprh_pd_data, &pd_list);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Could not attach to pm_domain\n");
	if (!ret)
		return dev_err_probe(dev, -EINVAL, "Got no genpd vdev\n");

	ret = devm_add_action_or_reset(dev, qcom_osm_detach_pds, pd_list);
	if (ret)
		return ret;

	/* The required device must be known before the table is populated */
	ret = dev_pm_opp_of_add_table(cpu_dev);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot add the OPP table\n");

	ret = devm_add_action_or_reset(dev, qcom_osm_remove_opps, cpu_dev);
	if (ret)
		return ret;

	ret = cprh_init_corners(pd_list->pd_devs[0], cpu_dev, cpr_data);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot initialize CPR corners\n");

	return 0;
}

/**
 * qcom_osm_gen_params() - Build the Lookup Table of a frequency domain
 * @cpu_dev:   First CPU device of the frequency domain
 * @cpr_data:  CPR data of the frequency domain
 * @lut:       Lookup Table to fill in
 * @cpu_count: Number of CPUs in the frequency domain
 * @index:     Frequency domain index
 *
 * Returns: Zero for success, otherwise negative value on errors.
 */
static int qcom_osm_gen_params(struct device *cpu_dev,
			       const struct cpr_ext_data *cpr_data,
			       struct qcom_osm_lut *lut, int cpu_count, int index)
{
	int apm_uV = cpr_data->apm_threshold_uV;
	int acc_uV = cpr_data->mem_acc_threshold_uV;
	struct device *dev = &qcom_osm.pdev->dev;
	unsigned long rate = 0;
	int count, i, ret;

	count = dev_pm_opp_get_opp_count(cpu_dev);
	if (count < 2 || count > LUT_MAX_ENTRIES)
		return dev_err_probe(dev, count < 0 ? count : -EINVAL,
				     "Got invalid number of OPPs: %d\n", count);

	/* If we get no APM voltage, the system is going to be unstable */
	if (apm_uV <= 0)
		return dev_err_probe(dev, -EINVAL, "Got invalid apm_uV value\n");

	lut->apm_vc = -1;
	lut->acc_vc = -1;

	for (i = 0; i < count; i++, rate++) {
		struct qcom_osm_params *row = &lut->rows[i];
		struct dev_pm_opp *opp;
		u32 l_val, uV, mV;

		opp = dev_pm_opp_find_freq_ceil(cpu_dev, &rate);
		if (IS_ERR(opp))
			return dev_err_probe(dev, -EINVAL, "Got bad OPP table from power domain\n");

		uV = dev_pm_opp_get_voltage(opp);
		dev_pm_opp_put(opp);

		ret = qcom_osm_pll(rate, &row->override_val);
		if (ret)
			return dev_err_probe(dev, ret, "No OSM PLL setting for %lu Hz\n", rate);

		row->spare_val = qcom_osm_spare(index, rate);

		if (lut->apm_vc < 0 && uV >= apm_uV)
			lut->apm_vc = i;
		if (lut->acc_vc < 0 && acc_uV > 0 && uV >= acc_uV)
			lut->acc_vc = i;

		mV = uV / 1000;
		if (mV < 150 || mV > 1400) {
			dev_err(dev, "Read invalid voltage: %u.\n", mV);
			return -EINVAL;
		}

		/* In the OSM firmware, "Virtual Corner" levels start from 0 */
		row->volt_lut_val = FIELD_PREP(LUT_VOLT_VC, i) | FIELD_PREP(LUT_VOLT, mV);

		/*
		 * Row 0, used in low power idle, runs from the alternate
		 * source. The cluster PLL cannot lock below L = 43, and a row
		 * asking for less stalls the OSM for good.
		 */
		l_val = div_u64(rate, xo_rate);
		row->freq_lut_val = FIELD_PREP(LUT_SRC, !!i) | l_val |
				    FIELD_PREP(LUT_CORE_COUNT, cpu_count) |
				    FIELD_PREP(LUT_PLL_DIV, i && l_val < OSM_PLL_MIN_LVAL);

		dev_dbg(dev, "[%d] freq=0x%x volt=0x%x override=0x%x spare=0x%x\n",
			i, row->freq_lut_val, row->volt_lut_val,
			row->override_val, row->spare_val);
	}

	if (acc_uV > 0 && lut->acc_vc < 0)
		lut->acc_vc = LUT_MAX_ENTRIES - 1;

	lut->num_rows = count;

	return 0;
}

static inline u32 qcom_osm_acd_regbit(u8 acd_reg_offset)
{
	return BIT(acd_reg_offset / 4);
}

static int qcom_osm_acd_write_autoxfer(void __iomem *acd_base, u32 val)
{
	u32 regval = 0;

	writel(val, acd_base + ACD_AUTOXFER_CFG);

	/* (Clear, then) Set AUTOXFER START */
	writel(0, acd_base + ACD_AUTOXFER);
	writel(1, acd_base + ACD_AUTOXFER);

	/* Poll for status: if the first bit is set the transfer is done. */
	return readl_poll_timeout(acd_base + ACD_AUTOXFER_STS, regval,
				  regval & BIT(0), 1, 3);
}

static int qcom_osm_acd_write_xfer(void __iomem *acd_base, u8 reg, u32 val)
{
	u32 regval = 0;

	/* Write to the register, then initiate manual transfer */
	writel(val, acd_base + reg);

	/* Clear write control register */
	writel(0, acd_base + ACD_WRITE_CTL);

	regval = (reg / 4) << ACD_WRITE_CTL_SELECT_SHIFT;
	regval |= ACD_WRITE_CTL_UPDATE_EN;
	writel(regval, acd_base + ACD_WRITE_CTL);

	/* Wait until ACD Local Transfer is done */
	return readl_poll_timeout(acd_base + ACD_WRITE_STS, regval,
				  regval & qcom_osm_acd_regbit(reg), 1, 3);
}

/**
 * qcom_osm_acd_init() - Initialize ACD params in the OSM
 * @cpu_dev:   CPU device
 * @ddata:     Frequency domain data
 * @index:     Instance number (CPU cluster number)
 *
 * On some SoCs it is required to send the ACD configuration parameters
 * to the OSM. This function takes the parameters from the SoC specific
 * configuration and writes them only if a "osm-acdN" iospace has been
 * declared (hence, it's present).
 *
 * Returns: Zero for success, otherwise negative number on error.
 */
static int qcom_osm_acd_init(struct device *cpu_dev,
			     struct qcom_osm_data *ddata, int index)
{
	struct platform_device *pdev = qcom_osm.pdev;
	const struct qcom_osm_acd_cfg *acd = qcom_osm.soc_data->acd;
	char acd_resname[16];
	void __iomem *acd_base;
	u32 rmask;
	int ret;

	snprintf(acd_resname, sizeof(acd_resname), "osm-acd%d", index);

	if (!acd || !platform_get_resource_byname(pdev, IORESOURCE_MEM, acd_resname)) {
		dev_vdbg(cpu_dev, "Skipping ACD initialization.\n");
		return 0;
	}

	acd_base = devm_platform_ioremap_resource_byname(pdev, acd_resname);
	if (IS_ERR(acd_base))
		return PTR_ERR(acd_base);

	writel(acd->tl_delay, acd_base + ACD_TL_DELAY);
	writel(acd->ctrl, acd_base + ACD_CTRL);
	writel(acd->softstart, acd_base + ACD_SOFTSTART);
	writel(acd->ext_intf0, acd_base + ACD_EXT_INTF);
	writel(acd->auto_xfer, acd_base + ACD_AUTOXFER_CTL);

	rmask = qcom_osm_acd_regbit(ACD_CTRL) |
		qcom_osm_acd_regbit(ACD_TL_DELAY) |
		qcom_osm_acd_regbit(ACD_SOFTSTART) |
		qcom_osm_acd_regbit(ACD_EXT_INTF);
	ret = qcom_osm_acd_write_autoxfer(acd_base, rmask);
	if (ret)
		return ret;

	/* Switch CPUSS clock source to ACD clock */
	ret = qcom_osm_acd_write_xfer(acd_base, ACD_GFMUX_CFG, 1);
	if (ret)
		return ret;

	/* (Set, then) Clear DCVS_SW */
	ret = qcom_osm_acd_write_xfer(acd_base, ACD_DCVS_SW, 1);
	if (ret)
		return ret;
	ret = qcom_osm_acd_write_xfer(acd_base, ACD_DCVS_SW, 0);
	if (ret)
		return ret;

	/* Wait for clock switch time */
	udelay(1);

	/* Program the final ACD external interface */
	ret = qcom_osm_acd_write_xfer(acd_base, ACD_EXT_INTF, acd->ext_intf1);
	if (ret)
		return ret;

	/* Initiate transfer of the final ACD value */
	rmask |= qcom_osm_acd_regbit(ACD_GFMUX_CFG);
	writel(rmask, acd_base + ACD_AUTOXFER_CFG);

	/* Wait for ACD to stabilize. Same wait as the OSM boot time... */
	udelay(OSM_BOOT_TIME_US);
	return 0;
}

static int qcom_osm_seq_write(phys_addr_t seq, int reg, u32 val)
{
	return qcom_scm_io_writel(seq + reg * 4, val);
}

/**
 * qcom_osm_write_lut() - Write Lookup Table params to the OSM
 * @cpu_dev:   First CPU device of the frequency domain
 * @ddata:     Frequency domain data
 * @cpu_count: Number of CPUs in the frequency domain
 * @index:     Frequency domain index
 *
 * Program all the Lookup Table (LUT) entries and the APM and MEM-ACC
 * thresholds of the sequencer. The boot firmware leaves the OSM
 * unprogrammed on these SoCs, and the hypervisor does not block writes
 * to it.
 *
 * Returns: Zero for success, otherwise negative number on error.
 */
static int qcom_osm_write_lut(struct device *cpu_dev,
			      struct qcom_osm_data *ddata,
			      int cpu_count, int index)
{
	struct qcom_osm_lut *lut __free(kfree) = kzalloc(sizeof(*lut), GFP_KERNEL);
	struct platform_device *pdev = qcom_osm.pdev;
	int acc_val[SEQ_MEM_ACC_MAX_LEVELS], acc_idx = 0;
	u32 acc_lval, last_spare = 1;
	struct cpr_ext_data cpr_data;
	struct resource *osm_rsrc;
	char osm_resname[16];
	int apm_vc, i, ret;
	phys_addr_t seq;

	if (!lut)
		return -ENOMEM;

	/* The sequencer is written through SCM calls, by its physical address */
	snprintf(osm_resname, sizeof(osm_resname), "osm-domain%d", index);
	osm_rsrc = platform_get_resource_byname(pdev, IORESOURCE_MEM, osm_resname);
	if (!osm_rsrc)
		return -ENODEV;

	seq = osm_rsrc->start + REG_SEQUENCER;

	ret = qcom_osm_init_opps(cpu_dev, &cpr_data);
	if (ret)
		return ret;

	ret = qcom_osm_gen_params(cpu_dev, &cpr_data, lut, cpu_count, index);
	if (ret)
		return dev_err_probe(cpu_dev, ret, "Couldn't generate OSM parameters\n");

	for (i = 0; i < LUT_MAX_ENTRIES; i++) {
		/* The rows after the last Virtual Corner repeat it */
		const struct qcom_osm_params *row = &lut->rows[min(i, lut->num_rows - 1)];
		int pos = i * LUT_ROW_SIZE;

		dev_dbg(cpu_dev, "Writing [%d] v:0x%x f:0x%x ovr:0x%x s:0x%x\n", i,
			row->volt_lut_val, row->freq_lut_val,
			row->override_val, row->spare_val);

		writel(i, ddata->base + REG_INDEX + pos);
		writel(row->volt_lut_val, ddata->base + REG_VOLT_LUT + pos);
		writel(row->freq_lut_val, ddata->base + REG_FREQ_LUT + pos);
		writel(row->override_val, ddata->base + REG_OVERRIDE_LUT + pos);
		writel(row->spare_val, ddata->base + REG_SPARE_LUT + pos);
	}

	/*
	 * The MEM-ACC crossovers are the pairs of corners between which the
	 * MEM-ACC level (spare_val, starting from 1) steps up, at most two.
	 *
	 * Example: (C = Corner Level - M = MEM-ACC Level)
	 *          C0 M1 - C1 M1 - C2 M2 - C3 M2 - C4 M2 - C5 M3
	 *          Pairs: 1-2, 4-5
	 */
	for (i = 0; i < lut->num_rows && acc_idx < SEQ_MEM_ACC_MAX_LEVELS; i++) {
		if (lut->rows[i].spare_val <= last_spare)
			continue;

		last_spare = lut->rows[i].spare_val;
		acc_val[acc_idx++] = i - 1;
		acc_val[acc_idx++] = i;
	}

	if (acc_idx < 2) {
		dev_err(&pdev->dev, "No mem-acc crossover found\n");
		return -EINVAL;
	}

	/*
	 * Some speed bins never reach MEM-ACC level 3. Program the second
	 * pair the way the vendor driver does in that case.
	 */
	if (acc_idx < SEQ_MEM_ACC_MAX_LEVELS) {
		acc_val[2] = 0;
		acc_val[3] = 1;
	}

	/* Some MSM8998 parts need MEM-ACC switched one corner early */
	if (lut->acc_vc >= 0) {
		int acc_vc = lut->acc_vc;

		if (acc_vc < LUT_MAX_ENTRIES - 1)
			acc_vc--;

		ret = qcom_osm_seq_write(seq, SEQ_MEM_ACC_CROSSOVER_VC, lut->num_rows + 1);
		if (ret)
			return ret;

		acc_val[2] = acc_vc - 1;
		acc_val[3] = max(acc_vc, 0);
		if (acc_val[2] <= acc_val[1])
			acc_val[1] = acc_val[2] - 1;
		if (acc_val[1] <= acc_val[0])
			acc_val[0] = acc_val[1] - 1;

		for (i = 0; i < SEQ_MEM_ACC_MAX_LEVELS; i++)
			if (acc_val[i] < 0)
				acc_val[i] = SEQ_VC_NONE;
	}

	for (i = 0; i < SEQ_MEM_ACC_MAX_LEVELS; i++) {
		ret = qcom_osm_seq_write(seq, SEQ_MEM_ACC_0 + i, acc_val[i]);
		if (ret)
			return ret;
	}
	dev_dbg(cpu_dev, "Wrote MEM-ACC Pairs: [%u-%u] [%u-%u]\n",
		acc_val[0], acc_val[1], acc_val[2], acc_val[3]);

	/* The L value of the first corner at MEM-ACC level 3, if any */
	if (acc_val[3] < lut->num_rows) {
		acc_lval = FIELD_GET(LUT_L_VAL, lut->rows[acc_val[3]].freq_lut_val);
		ret = qcom_osm_seq_write(seq, SEQ_MEM_ACC_LVAL, acc_lval);
		if (ret)
			return ret;
		dev_dbg(cpu_dev, "MEM-ACC L-Val is %u\n", acc_lval);
	}

	/*
	 * The first Virtual Corner that needs the APM switched from MX to APC.
	 * The APM corner of CPRh is appended to its LUT, right after the
	 * cluster DVFS corners.
	 */
	apm_vc = lut->apm_vc < 0 ? LUT_MAX_ENTRIES - 1 : lut->apm_vc;
	if (apm_vc)
		writel(apm_vc, ddata->base + REG_SEQ1);

	ret = qcom_osm_seq_write(seq, SEQ_APM_CROSSOVER_VC, lut->num_rows);
	if (ret)
		return ret;

	ret = qcom_osm_seq_write(seq, SEQ_APM_THRESH_VC, apm_vc);
	if (ret)
		return ret;

	/* 0xff is -1 to the sequencer: no corner below the threshold */
	ret = qcom_osm_seq_write(seq, SEQ_APM_THRESH_PREVC, apm_vc ? apm_vc - 1 : 0xff);
	if (ret)
		return ret;

	ret = qcom_osm_seq_write(seq, SEQ_APM_PARAM, 0x39 | apm_vc << 6);
	if (ret)
		return ret;
	dev_dbg(cpu_dev, "Wrote APM Pair: [%u-%u]\n", apm_vc - 1, apm_vc);

	return 0;
}

/**
 * qcom_osm_read_lut() - Read Lookup Table from the OSM
 * @cpu_dev:   CPU device
 * @policy:    CPUFreq policy structure
 *
 * The Operating State Manager Lookup Table can always be read, even
 * in case it was pre-programmed by the bootloader or by TrustZone.
 * Read the LUT from it in order to build OPPs containing DVFS info.
 *
 * Returns: Zero for success, otherwise negative number on errors.
 */
static int qcom_osm_read_lut(struct device *cpu_dev,
			     struct cpufreq_policy *policy)
{
	struct qcom_osm_data *drv_data = policy->driver_data;
	struct cpufreq_frequency_table *table;
	u32 data, freq, prev_freq = 0, volt;
	struct dev_pm_opp *opp;
	unsigned long rate;
	int i;

	table = kzalloc_objs(*table, LUT_MAX_ENTRIES + 1);
	if (!table)
		return -ENOMEM;

	/* Only the OPPs found in the LUT get enabled again */
	for (rate = 0; ; rate++) {
		opp = dev_pm_opp_find_freq_ceil(cpu_dev, &rate);
		if (IS_ERR(opp))
			break;

		dev_pm_opp_put(opp);
		dev_pm_opp_disable(cpu_dev, rate);
	}

	for (i = 0; i < LUT_MAX_ENTRIES; i++) {
		data = readl_relaxed(drv_data->base + REG_FREQ_LUT +
				      i * LUT_ROW_SIZE);
		if (FIELD_GET(LUT_SRC, data))
			freq = xo_rate * FIELD_GET(LUT_L_VAL, data) / 1000;
		else
			freq = cpu_hw_rate / 1000;

		/* The rows after the last frequency repeat it */
		if (freq == prev_freq)
			break;

		data = readl(drv_data->base + REG_VOLT_LUT + i * LUT_ROW_SIZE);
		volt = FIELD_GET(LUT_VOLT, data) * 1000;

		if (!qcom_osm_update_opp(cpu_dev, freq, volt)) {
			table[i].frequency = freq;
			dev_dbg(cpu_dev, "index=%d freq=%d\n", i, freq);
		} else {
			dev_warn(cpu_dev, "failed to update OPP for freq=%d\n", freq);
			table[i].frequency = CPUFREQ_ENTRY_INVALID;
		}

		prev_freq = freq;
	}

	table[i].frequency = CPUFREQ_TABLE_END;
	policy->freq_table = table;

	return 0;
}

/* Get the frequency domain of a CPU */
static int qcom_osm_cpu_domain(int cpu)
{
	struct of_phandle_args args;
	struct device_node *cpu_np;
	int ret;

	cpu_np = of_cpu_device_node_get(cpu);
	if (!cpu_np)
		return -ENODEV;

	ret = of_parse_phandle_with_args(cpu_np, "qcom,freq-domain",
					 "#freq-domain-cells", 0, &args);
	of_node_put(cpu_np);
	if (ret)
		return ret;

	of_node_put(args.np);

	return args.args[0] < OSM_NUM_DOMAINS ? args.args[0] : -EINVAL;
}

/*
 * qcom_get_related_cpus - Get mask of CPUs in the same frequency domain
 * @index: Frequency domain index
 * @m:     Returned CPU mask
 *
 * Returns: Count of CPUs inserted in the cpumask or negative number for error.
 */
static int qcom_get_related_cpus(int index, struct cpumask *m)
{
	int count = 0;
	int cpu;

	for_each_present_cpu(cpu) {
		if (qcom_osm_cpu_domain(cpu) != index)
			continue;

		cpumask_set_cpu(cpu, m);
		count++;
	}

	return count > 0 ? count : -EINVAL;
}

static const struct qcom_osm_acd_cfg msm8998_osm_acd = {
	.tl_delay = 38417,
	.ctrl = 0x2b5ffd,
	.softstart = 0x501,
	.ext_intf0 = 0x2cf9ae8,
	.ext_intf1 = 0x2cf9afe,
	.auto_xfer = 0x15,
};

static const struct qcom_osm_soc_data msm8998_soc_data = {
	.memacc = {
		{ 1094400000, 1824000000 },
		{ 1190400000, 2035200000 },
	},
	.acd = &msm8998_osm_acd,
	.pc_override = true,
};

static const struct qcom_osm_soc_data sdm630_soc_data = {
	.osm_freqs = sdm660_osm_freqs,
	.num_osm_freqs = ARRAY_SIZE(sdm660_osm_freqs),
	.memacc = {
		{ 1094400000, 1843200000 },
		{ 1344000000, 2208000000 },
	},
};

static const struct qcom_osm_soc_data sdm660_soc_data = {
	.osm_freqs = sdm660_osm_freqs,
	.num_osm_freqs = ARRAY_SIZE(sdm660_osm_freqs),
	.memacc = {
		{ 1113600000, 1843200000 },
		{ 1401600000, 2208000000 },
	},
};

static const struct of_device_id qcom_osm_match[] = {
	{ .compatible = "qcom,msm8998-cpufreq-hw", .data = &msm8998_soc_data },
	{ .compatible = "qcom,sdm630-cpufreq-hw", .data = &sdm630_soc_data },
	{ .compatible = "qcom,sdm660-cpufreq-hw", .data = &sdm660_soc_data },
	{}
};
MODULE_DEVICE_TABLE(of, qcom_osm_match);

/**
 * qcom_osm_setup() - Setup and enable the OSM
 * @cpu_dev:   First CPU device of the frequency domain
 * @drv_data:  Frequency domain data
 * @cpu_count: Number of CPUs in the frequency domain
 * @index:     Frequency domain index
 *
 * On some platforms, the Operating State Manager (OSM) is not getting
 * programmed by the bootloader, nor by TrustZone before booting the OS
 * and its register space is not write-protected by the hypervisor.
 * In this case, to achieve CPU DVFS, it is needed to program it from
 * the OS itself, which includes setting LUT and all the various tunables
 * that are required for it to manage the CPU frequencies and voltages
 * on its own.
 * Calling this function on a platform that had the OSM set-up by TZ
 * will result in a hypervisor fault with system reboot in most cases.
 *
 * Returns: Zero for success, otherwise negative number on errors.
 */
static int qcom_osm_setup(struct device *cpu_dev,
			  struct qcom_osm_data *drv_data,
			  int cpu_count, int index)
{
	u32 val;
	int ret;

	ret = qcom_osm_write_lut(cpu_dev, drv_data, cpu_count, index);
	if (ret)
		return dev_err_probe(cpu_dev, ret, "Couldn't write LUT to hardware\n");

	/* Set OSM to XO clock ratio and use XO edge for the cycle counter */
	val = FIELD_PREP(CYCLE_COUNTER_CLK_RATIO, OSM_XO_RATIO_VAL);
	val |= CYCLE_COUNTER_USE_XO_EDGE;

	/* Enable the CPU cycle counter */
	val |= BIT(0);
	writel(val, drv_data->base + REG_CYCLE_COUNTER);

	/* CoreCount DCVS Policy: Wait time for frequency inc/decrement */
	val = FIELD_PREP(HYSTERESIS_UP_MASK, HYSTERESIS_CC_NS);
	val |= FIELD_PREP(HYSTERESIS_DN_MASK, HYSTERESIS_CC_NS);
	writel(val, drv_data->base + REG_SPM_CC_HYST);

	/* Set the frequency index 0 and override for cluster power collapse */
	writel(qcom_osm.soc_data->pc_override ? BIT(0) : 0,
	       drv_data->base + REG_CC_ZERO_BEHAV);

	/* Treat cores in retention as active */
	writel(0, drv_data->base + REG_SPM_CORE_RET_MAP);

	/* Enable CoreCount based DCVS */
	writel(0, drv_data->base + REG_SPM_CC_DCVS_DIS);

	/* CoreCount DCVS-LLM Policy: Wait time for frequency inc/decrement */
	val = FIELD_PREP(HYSTERESIS_UP_MASK, HYSTERESIS_LLM_NS);
	val |= FIELD_PREP(HYSTERESIS_DN_MASK, HYSTERESIS_LLM_NS);
	writel(val, drv_data->base + REG_LLM_FREQ_VOTE_HYST);

	/* CoreCount DCVS-LLM Policy: Wait time for voltage inc/decrement */
	val = FIELD_PREP(HYSTERESIS_UP_MASK, HYSTERESIS_LLM_NS);
	val |= FIELD_PREP(HYSTERESIS_DN_MASK, HYSTERESIS_LLM_NS);
	writel(val, drv_data->base + REG_LLM_VOLT_VOTE_HYST);

	/* Enable LLM frequency+voltage voting */
	writel(0, drv_data->base + REG_LLM_INTF_DCVS_DIS);

	/* Setup Boost FSM Timers */
	qcom_osm_boost_setup(drv_data->base + REG_CC_BOOST_TIMER);
	qcom_osm_boost_setup(drv_data->base + REG_DCVS_BOOST_TIMER);
	qcom_osm_boost_setup(drv_data->base + REG_PS_BOOST_TIMER);

	/* PLL signal timing control for Boost */
	writel(BOOST_SYNC_DELAY, drv_data->base + REG_BOOST_SYNC_DELAY);

	/* Setup WFx and PC/RET droop unstall */
	val = FIELD_PREP(DROOP_TIMER1, DROOP_TIMER_NS);
	val |= FIELD_PREP(DROOP_TIMER0, DROOP_TIMER_NS);
	writel(val, drv_data->base + REG_DROOP_UNSTALL_CTRL);

	/* Setup WFx and PC/RET droop wait-to-release */
	val = FIELD_PREP(DROOP_TIMER1, DROOP_WAIT_RELEASE_TIMER_NS);
	val |= FIELD_PREP(DROOP_TIMER0, DROOP_WAIT_RELEASE_TIMER_NS);
	writel(val, drv_data->base + REG_DROOP_WAIT_RELEASE_CTRL);

	/* PLL signal timing control for Droop */
	writel(1, drv_data->base + REG_DROOP_SYNC_DELAY);

	/* Setup DCVS timers */
	writel(DROOP_RELEASE_TIMER_NS,
	       drv_data->base + REG_DROOP_RELEASE_CTRL);
	writel(DROOP_TIMER_NS, drv_data->base + REG_DROOP_TIMER_CTRL);

	/* Setup Droop control */
	val = readl(drv_data->base + REG_DROOP_CTRL);
	val |= DROOP_CTRL_VAL;
	writel(val, drv_data->base + REG_DROOP_CTRL);

	/* Enable CC-Boost, DCVS-Boost, PS-Boost, WFx, PC/RET, DCVS FSM */
	val = readl(drv_data->base + REG_PDN_FSM_CTRL);
	val |= CC_BOOST_EN | PS_BOOST_EN | DCVS_BOOST_EN;
	val |= WFX_DROOP_EN | PC_RET_EXIT_DROOP_EN | DCVS_DROOP_EN;
	writel(val, drv_data->base + REG_PDN_FSM_CTRL);

	/* Enable PLL Droop Override */
	val = PLL_OVERRIDE_DROOP_EN;
	writel(val, drv_data->base + REG_PLL_OVERRIDE);

	/* Initialize the Adaptive Clock Distribution */
	ret = qcom_osm_acd_init(cpu_dev, drv_data, index);
	if (ret)
		return ret;

	return 0;
}

static int qcom_osm_cpu_init(struct cpufreq_policy *policy)
{
	struct platform_device *pdev = qcom_osm.pdev;
	struct device *dev = &pdev->dev;
	struct device *cpu_dev;
	struct qcom_osm_data *data;
	int ret, index;

	cpu_dev = get_cpu_device(policy->cpu);
	if (!cpu_dev) {
		pr_err("%s: failed to get cpu%d device\n", __func__,
		       policy->cpu);
		return -ENODEV;
	}

	index = qcom_osm_cpu_domain(policy->cpu);
	if (index < 0)
		return index;

	data = &qcom_osm.data[index];
	policy->driver_data = data;

	qcom_get_related_cpus(index, policy->cpus);

	policy->dvfs_possible_from_any_cpu = true;

	/* HW should be in enabled state to proceed */
	if (!(readl_relaxed(data->base + REG_ENABLE) & 0x1)) {
		dev_err(dev, "Domain-%d cpufreq hardware not enabled\n", index);
		return -ENODEV;
	}

	ret = qcom_osm_read_lut(cpu_dev, policy);
	if (ret) {
		dev_err(dev, "Domain-%d failed to read LUT\n", index);
		return ret;
	}

	ret = dev_pm_opp_get_opp_count(cpu_dev);
	if (ret <= 0) {
		dev_err(cpu_dev, "Failed to add OPPs\n");
		kfree(policy->freq_table);
		policy->freq_table = NULL;
		return -ENODEV;
	}

	data->policy = policy;

	return 0;
}

static void qcom_osm_cpu_exit(struct cpufreq_policy *policy)
{
	struct qcom_osm_data *data = policy->driver_data;

	data->policy = NULL;
	kfree(policy->freq_table);
}

static struct cpufreq_driver qcom_osm_cpufreq_driver = {
	.flags		= CPUFREQ_NEED_INITIAL_FREQ_CHECK |
			  CPUFREQ_HAVE_GOVERNOR_PER_POLICY |
			  CPUFREQ_IS_COOLING_DEV,
	.verify		= cpufreq_generic_frequency_table_verify,
	.target_index	= qcom_osm_target_index,
	.get		= qcom_osm_get,
	.init		= qcom_osm_cpu_init,
	.exit		= qcom_osm_cpu_exit,
	.register_em	= cpufreq_register_em_with_opp,
	.name		= "qcom-cpufreq-osm",
};

/*
 * The OSM timers and the cycle counter ratio assume a 200 MHz OSM clock, which
 * the bootloader does not necessarily leave behind.
 */
static int qcom_osm_clk_init(struct platform_device *pdev)
{
	void __iomem *rcg;
	u32 val;

	if (!platform_get_resource_byname(pdev, IORESOURCE_MEM, "osm-rcg"))
		return 0;

	rcg = devm_platform_ioremap_resource_byname(pdev, "osm-rcg");
	if (IS_ERR(rcg))
		return PTR_ERR(rcg);

	writel(OSM_RCG_CFG_200MHZ, rcg + OSM_RCG_CFG);
	writel(readl(rcg + OSM_RCG_CMD) | OSM_RCG_CMD_UPDATE, rcg + OSM_RCG_CMD);

	return readl_poll_timeout(rcg + OSM_RCG_CMD, val,
				  !(val & OSM_RCG_CMD_UPDATE), 1, 100);
}

static unsigned long qcom_osm_recalc_rate(struct clk_hw *hw, unsigned long parent_rate)
{
	struct qcom_osm_data *data = container_of(hw, struct qcom_osm_data, cpu_clk);

	return qcom_osm_get_freq(data->policy) * HZ_PER_KHZ;
}

/*
 * Since we cannot determine the closest rate of the target rate, let's just
 * return the actual rate at which the clock is running at. This is needed to
 * make clk_set_rate() API work properly.
 */
static int qcom_osm_determine_rate(struct clk_hw *hw, struct clk_rate_request *req)
{
	req->rate = qcom_osm_recalc_rate(hw, 0);

	return 0;
}

static const struct clk_ops qcom_osm_clk_ops = {
	.recalc_rate = qcom_osm_recalc_rate,
	.determine_rate = qcom_osm_determine_rate,
};

static int qcom_osm_probe(struct platform_device *pdev)
{
	const struct qcom_osm_soc_data *soc_data;
	struct clk_hw_onecell_data *clk_data;
	struct device *dev = &pdev->dev;
	struct platform_device *pd_dev;
	struct device_node *pd_node;
	struct device *cpu_dev;
	struct clk *clk;
	unsigned long enabled = 0;
	bool bound;
	int i, ret;

	cpu_dev = get_cpu_device(0);
	if (!cpu_dev)
		return -EPROBE_DEFER;

	soc_data = of_device_get_match_data(&pdev->dev);
	if (!soc_data)
		return -EINVAL;

	/* The sequencer is programmed through SCM calls */
	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	/*
	 * The LUT is built from the corners of the CPRh power domain, so it
	 * has to be bound first.
	 */
	pd_node = of_parse_phandle(cpu_dev->of_node, "power-domains", 0);
	if (!pd_node)
		return dev_err_probe(dev, -ENODEV, "CPU power domain not found\n");

	pd_dev = of_find_device_by_node(pd_node);
	of_node_put(pd_node);
	bound = pd_dev && device_is_bound(&pd_dev->dev);
	if (pd_dev)
		put_device(&pd_dev->dev);
	if (!bound)
		return dev_err_probe(dev, -EPROBE_DEFER, "waiting for the CPRh\n");

	ret = qcom_osm_clk_init(pdev);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot set the OSM clock\n");

	clk = clk_get(dev, "xo");
	if (IS_ERR(clk))
		return PTR_ERR(clk);

	xo_rate = clk_get_rate(clk);
	clk_put(clk);

	/* LUT row 0 runs the CPUs from the alternate clock */
	clk = devm_clk_get_enabled(dev, "alternate");
	if (IS_ERR(clk))
		return PTR_ERR(clk);

	cpu_hw_rate = clk_get_rate(clk);

	qcom_osm.pdev = pdev;

	/* Check for optional interconnect paths on CPU0 */
	ret = dev_pm_opp_of_find_icc_paths(cpu_dev, NULL);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to find icc paths\n");

	memset(qcom_osm.data, 0, sizeof(qcom_osm.data));
	qcom_osm.soc_data = soc_data;

	clk_data = devm_kzalloc(dev, struct_size(clk_data, hws, OSM_NUM_DOMAINS), GFP_KERNEL);
	if (!clk_data)
		return -ENOMEM;

	clk_data->num = OSM_NUM_DOMAINS;

	for (i = 0; i < OSM_NUM_DOMAINS; i++) {
		struct qcom_osm_data *data = &qcom_osm.data[i];
		struct clk_init_data clk_init = {};
		void __iomem *base;
		char name[16];

		base = devm_platform_ioremap_resource(pdev, i);
		if (IS_ERR(base)) {
			dev_err(dev, "Failed to map resource index %d\n", i);
			return PTR_ERR(base);
		}

		data->base = base;

		/* Register CPU clock for each frequency domain */
		snprintf(name, sizeof(name), "qcom_cpufreq%d", i);
		clk_init.name = name;
		clk_init.flags = CLK_GET_RATE_NOCACHE;
		clk_init.ops = &qcom_osm_clk_ops;
		data->cpu_clk.init = &clk_init;

		ret = devm_clk_hw_register(dev, &data->cpu_clk);
		if (ret < 0) {
			dev_err(dev, "Failed to register clock %d: %d\n", i, ret);
			return ret;
		}

		clk_data->hws[i] = &data->cpu_clk;
	}

	for (i = 0; i < OSM_NUM_DOMAINS; i++) {
		struct cpumask cpus;
		int cpu_count;

		cpumask_clear(&cpus);
		cpu_count = qcom_get_related_cpus(i, &cpus);
		if (cpu_count < 0) {
			dev_info(dev, "No CPUs in domain %d\n", i);
			continue;
		}

		cpu_dev = get_cpu_device(cpumask_first(&cpus));
		ret = qcom_osm_setup(cpu_dev, &qcom_osm.data[i], cpu_count, i);
		if (ret)
			return dev_err_probe(dev, ret, "Cannot set up OSM domain %d\n", i);

		ret = dev_pm_opp_set_sharing_cpus(cpu_dev, &cpus);
		if (ret)
			return ret;

		enabled |= BIT(i);
	}

	for (i = 0; i < OSM_NUM_DOMAINS; i++)
		if (enabled & BIT(i))
			writel(1, qcom_osm.data[i].base + REG_ENABLE);
	udelay(OSM_BOOT_TIME_US);

	ret = devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, clk_data);
	if (ret < 0) {
		dev_err(dev, "Failed to add clock provider\n");
		return ret;
	}

	ret = cpufreq_register_driver(&qcom_osm_cpufreq_driver);
	if (ret)
		dev_err(dev, "CPUFreq OSM driver failed to register\n");

	return ret;
}

static void qcom_osm_remove(struct platform_device *pdev)
{
	cpufreq_unregister_driver(&qcom_osm_cpufreq_driver);
}

static struct platform_driver qcom_osm_platform_driver = {
	.probe = qcom_osm_probe,
	.remove = qcom_osm_remove,
	.driver = {
		.name = "qcom-cpufreq-osm",
		.of_match_table = qcom_osm_match,
	},
};

static int __init qcom_osm_init(void)
{
	return platform_driver_register(&qcom_osm_platform_driver);
}
postcore_initcall(qcom_osm_init);

static void __exit qcom_osm_exit(void)
{
	platform_driver_unregister(&qcom_osm_platform_driver);
}
module_exit(qcom_osm_exit);

MODULE_DESCRIPTION("Qualcomm OSM v1 CPUFreq driver");
MODULE_LICENSE("GPL");
