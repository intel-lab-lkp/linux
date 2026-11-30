// SPDX-License-Identifier: GPL-2.0-only
/*
 * AD9523 SPI Low Jitter Clock Generator
 *
 * Copyright 2012 Analog Devices Inc.
 */

#include <linux/bitops.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/spi/spi.h>
#include <linux/regulator/consumer.h>
#include <linux/gpio/consumer.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/delay.h>
#include <linux/units.h>

#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>

#define AD9523_READ	(1 << 15)
#define AD9523_WRITE	(0 << 15)
#define AD9523_CNT(x)	(((x) - 1) << 13)
#define AD9523_ADDR(x)	((x) & 0xFFF)

#define AD9523_R1B	(1 << 16)
#define AD9523_R2B	(2 << 16)
#define AD9523_R3B	(3 << 16)
#define AD9523_TRANSF_LEN(x)			((x) >> 16)

#define AD9523_SERIAL_PORT_CONFIG		(AD9523_R1B | 0x0)
#define AD9523_VERSION_REGISTER			(AD9523_R1B | 0x2)
#define AD9523_PART_REGISTER			(AD9523_R1B | 0x3)
#define AD9523_READBACK_CTRL			(AD9523_R1B | 0x4)

#define AD9523_EEPROM_CUSTOMER_VERSION_ID	(AD9523_R2B | 0x6)

#define AD9523_PLL1_REF_A_DIVIDER		(AD9523_R2B | 0x11)
#define AD9523_PLL1_REF_B_DIVIDER		(AD9523_R2B | 0x13)
#define AD9523_PLL1_REF_TEST_DIVIDER		(AD9523_R1B | 0x14)
#define AD9523_PLL1_FEEDBACK_DIVIDER		(AD9523_R2B | 0x17)
#define AD9523_PLL1_CHARGE_PUMP_CTRL		(AD9523_R2B | 0x19)
#define AD9523_PLL1_INPUT_RECEIVERS_CTRL	(AD9523_R1B | 0x1A)
#define AD9523_PLL1_REF_CTRL			(AD9523_R1B | 0x1B)
#define AD9523_PLL1_MISC_CTRL			(AD9523_R1B | 0x1C)
#define AD9523_PLL1_LOOP_FILTER_CTRL		(AD9523_R1B | 0x1D)

#define AD9523_PLL2_CHARGE_PUMP			(AD9523_R1B | 0xF0)
#define AD9523_PLL2_FEEDBACK_DIVIDER_AB		(AD9523_R1B | 0xF1)
#define AD9523_PLL2_CTRL			(AD9523_R1B | 0xF2)
#define AD9523_PLL2_VCO_CTRL			(AD9523_R1B | 0xF3)
#define AD9523_PLL2_VCO_DIVIDER			(AD9523_R1B | 0xF4)
#define AD9523_PLL2_LOOP_FILTER_CTRL		(AD9523_R2B | 0xF6)
#define AD9523_PLL2_R2_DIVIDER			(AD9523_R1B | 0xF7)

#define AD9523_CHANNEL_CLOCK_DIST(ch)		(AD9523_R3B | (0x192 + 3 * ch))

#define AD9523_PLL1_OUTPUT_CTRL			(AD9523_R1B | 0x1BA)
#define AD9523_PLL1_OUTPUT_CHANNEL_CTRL		(AD9523_R1B | 0x1BB)

#define AD9523_READBACK_0			(AD9523_R1B | 0x22C)
#define AD9523_READBACK_1			(AD9523_R1B | 0x22D)

#define AD9523_STATUS_SIGNALS			(AD9523_R3B | 0x232)
#define AD9523_POWER_DOWN_CTRL			(AD9523_R1B | 0x233)
#define AD9523_IO_UPDATE			(AD9523_R1B | 0x234)

#define AD9523_EEPROM_DATA_XFER_STATUS		(AD9523_R1B | 0xB00)
#define AD9523_EEPROM_ERROR_READBACK		(AD9523_R1B | 0xB01)
#define AD9523_EEPROM_CTRL1			(AD9523_R1B | 0xB02)
#define AD9523_EEPROM_CTRL2			(AD9523_R1B | 0xB03)

/* AD9523_SERIAL_PORT_CONFIG */

#define AD9523_SER_CONF_SDO_ACTIVE		(1 << 7)
#define AD9523_SER_CONF_SOFT_RESET		(1 << 5)

/* AD9523_READBACK_CTRL */
#define AD9523_READBACK_CTRL_READ_BUFFERED	(1 << 0)

/* AD9523_PLL1_CHARGE_PUMP_CTRL */
#define AD9523_PLL1_CHARGE_PUMP_CURRENT_nA(x)	(((x) / 500) & 0x7F)
#define AD9523_PLL1_CHARGE_PUMP_TRISTATE	(1 << 7)
#define AD9523_PLL1_CHARGE_PUMP_MODE_NORMAL	(3 << 8)
#define AD9523_PLL1_CHARGE_PUMP_MODE_PUMP_DOWN	(2 << 8)
#define AD9523_PLL1_CHARGE_PUMP_MODE_PUMP_UP	(1 << 8)
#define AD9523_PLL1_CHARGE_PUMP_MODE_TRISTATE	(0 << 8)
#define AD9523_PLL1_BACKLASH_PW_MIN		(0 << 10)
#define AD9523_PLL1_BACKLASH_PW_LOW		(1 << 10)
#define AD9523_PLL1_BACKLASH_PW_HIGH		(2 << 10)
#define AD9523_PLL1_BACKLASH_PW_MAX		(3 << 10)

/* AD9523_PLL1_INPUT_RECEIVERS_CTRL */
#define AD9523_PLL1_REF_TEST_RCV_EN		(1 << 7)
#define AD9523_PLL1_REFB_DIFF_RCV_EN		(1 << 6)
#define AD9523_PLL1_REFA_DIFF_RCV_EN		(1 << 5)
#define AD9523_PLL1_REFB_RCV_EN			(1 << 4)
#define AD9523_PLL1_REFA_RCV_EN			(1 << 3)
#define AD9523_PLL1_REFA_REFB_PWR_CTRL_EN	(1 << 2)
#define AD9523_PLL1_OSC_IN_CMOS_NEG_INP_EN	(1 << 1)
#define AD9523_PLL1_OSC_IN_DIFF_EN		(1 << 0)

/* AD9523_PLL1_REF_CTRL */
#define AD9523_PLL1_BYPASS_REF_TEST_DIV_EN	(1 << 7)
#define AD9523_PLL1_BYPASS_FEEDBACK_DIV_EN	(1 << 6)
#define AD9523_PLL1_ZERO_DELAY_MODE_INT		(1 << 5)
#define AD9523_PLL1_ZERO_DELAY_MODE_EXT		(0 << 5)
#define AD9523_PLL1_OSC_IN_PLL_FEEDBACK_EN	(1 << 4)
#define AD9523_PLL1_ZD_IN_CMOS_NEG_INP_EN	(1 << 3)
#define AD9523_PLL1_ZD_IN_DIFF_EN		(1 << 2)
#define AD9523_PLL1_REFB_CMOS_NEG_INP_EN	(1 << 1)
#define AD9523_PLL1_REFA_CMOS_NEG_INP_EN	(1 << 0)

/* AD9523_PLL1_MISC_CTRL */
#define AD9523_PLL1_REFB_INDEP_DIV_CTRL_EN	(1 << 7)
#define AD9523_PLL1_OSC_CTRL_FAIL_VCC_BY2_EN	(1 << 6)
#define AD9523_PLL1_REF_MODE(x)			((x) << 2)
#define AD9523_PLL1_BYPASS_REFB_DIV		(1 << 1)
#define AD9523_PLL1_BYPASS_REFA_DIV		(1 << 0)

/* AD9523_PLL1_LOOP_FILTER_CTRL */
#define AD9523_PLL1_LOOP_FILTER_RZERO(x)	((x) & 0xF)

/* AD9523_PLL2_CHARGE_PUMP */
#define AD9523_PLL2_CHARGE_PUMP_CURRENT_nA(x)	((x) / 3500)

/* AD9523_PLL2_FEEDBACK_DIVIDER_AB */
#define AD9523_PLL2_FB_NDIV_A_CNT(x)		(((x) & 0x3) << 6)
#define AD9523_PLL2_FB_NDIV_B_CNT(x)		(((x) & 0x3F) << 0)
#define AD9523_PLL2_FB_NDIV(a, b)		(4 * (b) + (a))

/* AD9523_PLL2_CTRL */
#define AD9523_PLL2_CHARGE_PUMP_MODE_NORMAL	(3 << 0)
#define AD9523_PLL2_CHARGE_PUMP_MODE_PUMP_DOWN	(2 << 0)
#define AD9523_PLL2_CHARGE_PUMP_MODE_PUMP_UP	(1 << 0)
#define AD9523_PLL2_CHARGE_PUMP_MODE_TRISTATE	(0 << 0)
#define AD9523_PLL2_BACKLASH_PW_MIN		(0 << 2)
#define AD9523_PLL2_BACKLASH_PW_LOW		(1 << 2)
#define AD9523_PLL2_BACKLASH_PW_HIGH		(2 << 2)
#define AD9523_PLL2_BACKLASH_PW_MAX		(3 << 1)
#define AD9523_PLL2_BACKLASH_CTRL_EN		(1 << 4)
#define AD9523_PLL2_FREQ_DOUBLER_EN		(1 << 5)
#define AD9523_PLL2_LOCK_DETECT_PWR_DOWN_EN	(1 << 7)

/* AD9523_PLL2_VCO_CTRL */
#define AD9523_PLL2_VCO_CALIBRATE		(1 << 1)
#define AD9523_PLL2_FORCE_VCO_MIDSCALE		(1 << 2)
#define AD9523_PLL2_FORCE_REFERENCE_VALID	(1 << 3)
#define AD9523_PLL2_FORCE_RELEASE_SYNC		(1 << 4)

/* AD9523_PLL2_VCO_DIVIDER */
#define AD9523_PLL2_VCO_DIV_M1(x)		((((x) - 3) & 0x3) << 0)
#define AD9523_PLL2_VCO_DIV_M2(x)		((((x) - 3) & 0x3) << 4)
#define AD9523_PLL2_VCO_DIV_M1_PWR_DOWN_EN	(1 << 2)
#define AD9523_PLL2_VCO_DIV_M2_PWR_DOWN_EN	(1 << 6)

/* AD9523_PLL2_LOOP_FILTER_CTRL */
#define AD9523_PLL2_LOOP_FILTER_CPOLE1(x)	(((x) & 0x7) << 0)
#define AD9523_PLL2_LOOP_FILTER_RZERO(x)	(((x) & 0x7) << 3)
#define AD9523_PLL2_LOOP_FILTER_RPOLE2(x)	(((x) & 0x7) << 6)
#define AD9523_PLL2_LOOP_FILTER_RZERO_BYPASS_EN	(1 << 8)

/* AD9523_PLL2_R2_DIVIDER */
#define AD9523_PLL2_R2_DIVIDER_VAL(x)		(((x) & 0x1F) << 0)

/* AD9523_CHANNEL_CLOCK_DIST */
#define AD9523_CLK_DIST_DIV_PHASE(x)		(((x) & 0x3F) << 18)
#define AD9523_CLK_DIST_DIV_PHASE_REV(x)	(((x) >> 18) & 0x3F)
#define AD9523_CLK_DIST_DIV(x)			((((x) - 1) & 0x3FF) << 8)
#define AD9523_CLK_DIST_DIV_REV(x)		((((x) >> 8) & 0x3FF) + 1)
#define AD9523_CLK_DIST_INV_DIV_OUTPUT_EN	(1 << 7)
#define AD9523_CLK_DIST_IGNORE_SYNC_EN		(1 << 6)
#define AD9523_CLK_DIST_PWR_DOWN_EN		(1 << 5)
#define AD9523_CLK_DIST_LOW_PWR_MODE_EN		(1 << 4)
#define AD9523_CLK_DIST_DRIVER_MODE(x)		(((x) & 0xF) << 0)

/* AD9523_PLL1_OUTPUT_CTRL */
#define AD9523_PLL1_OUTP_CTRL_VCO_DIV_SEL_CH6_M2	(1 << 7)
#define AD9523_PLL1_OUTP_CTRL_VCO_DIV_SEL_CH5_M2	(1 << 6)
#define AD9523_PLL1_OUTP_CTRL_VCO_DIV_SEL_CH4_M2	(1 << 5)
#define AD9523_PLL1_OUTP_CTRL_CMOS_DRV_WEAK		(1 << 4)
#define AD9523_PLL1_OUTP_CTRL_OUTPUT_DIV_1		(0 << 0)
#define AD9523_PLL1_OUTP_CTRL_OUTPUT_DIV_2		(1 << 0)
#define AD9523_PLL1_OUTP_CTRL_OUTPUT_DIV_4		(2 << 0)
#define AD9523_PLL1_OUTP_CTRL_OUTPUT_DIV_8		(4 << 0)
#define AD9523_PLL1_OUTP_CTRL_OUTPUT_DIV_16		(8 << 0)

/* AD9523_PLL1_OUTPUT_CHANNEL_CTRL */
#define AD9523_PLL1_OUTP_CH_CTRL_OUTPUT_PWR_DOWN_EN	(1 << 7)
#define AD9523_PLL1_OUTP_CH_CTRL_VCO_DIV_SEL_CH9_M2	(1 << 6)
#define AD9523_PLL1_OUTP_CH_CTRL_VCO_DIV_SEL_CH8_M2	(1 << 5)
#define AD9523_PLL1_OUTP_CH_CTRL_VCO_DIV_SEL_CH7_M2	(1 << 4)
#define AD9523_PLL1_OUTP_CH_CTRL_VCXO_SRC_SEL_CH3	(1 << 3)
#define AD9523_PLL1_OUTP_CH_CTRL_VCXO_SRC_SEL_CH2	(1 << 2)
#define AD9523_PLL1_OUTP_CH_CTRL_VCXO_SRC_SEL_CH1	(1 << 1)
#define AD9523_PLL1_OUTP_CH_CTRL_VCXO_SRC_SEL_CH0	(1 << 0)

/* AD9523_READBACK_0 */
#define AD9523_READBACK_0_STAT_PLL2_REF_CLK		(1 << 7)
#define AD9523_READBACK_0_STAT_PLL2_FB_CLK		(1 << 6)
#define AD9523_READBACK_0_STAT_VCXO			(1 << 5)
#define AD9523_READBACK_0_STAT_REF_TEST			(1 << 4)
#define AD9523_READBACK_0_STAT_REFB			(1 << 3)
#define AD9523_READBACK_0_STAT_REFA			(1 << 2)
#define AD9523_READBACK_0_STAT_PLL2_LD			(1 << 1)
#define AD9523_READBACK_0_STAT_PLL1_LD			(1 << 0)

/* AD9523_READBACK_1 */
#define AD9523_READBACK_1_HOLDOVER_ACTIVE		(1 << 3)
#define AD9523_READBACK_1_AUTOMODE_SEL_REFB		(1 << 2)
#define AD9523_READBACK_1_VCO_CALIB_IN_PROGRESS		(1 << 0)

/* AD9523_STATUS_SIGNALS */
#define AD9523_STATUS_SIGNALS_SYNC_MAN_CTRL		(1 << 16)
#define AD9523_STATUS_MONITOR_01_PLL12_LOCKED		(0x302)
/* AD9523_POWER_DOWN_CTRL */
#define AD9523_POWER_DOWN_CTRL_PLL1_PWR_DOWN		(1 << 2)
#define AD9523_POWER_DOWN_CTRL_PLL2_PWR_DOWN		(1 << 1)
#define AD9523_POWER_DOWN_CTRL_DIST_PWR_DOWN		(1 << 0)

/* AD9523_IO_UPDATE */
#define AD9523_IO_UPDATE_EN				(1 << 0)

/* AD9523_EEPROM_DATA_XFER_STATUS */
#define AD9523_EEPROM_DATA_XFER_IN_PROGRESS		(1 << 0)

/* AD9523_EEPROM_ERROR_READBACK */
#define AD9523_EEPROM_ERROR_READBACK_FAIL		(1 << 0)

/* AD9523_EEPROM_CTRL1 */
#define AD9523_EEPROM_CTRL1_SOFT_EEPROM			(1 << 1)
#define AD9523_EEPROM_CTRL1_EEPROM_WRITE_PROT_DIS	(1 << 0)

/* AD9523_EEPROM_CTRL2 */
#define AD9523_EEPROM_CTRL2_REG2EEPROM			(1 << 0)

#define AD9523_NUM_CHAN					14

#define AD9523_VCO_FREQ_MIN				(2940 * HZ_PER_MHZ)
#define AD9523_VCO_FREQ_MAX				(3100 * HZ_PER_MHZ)
#define AD9523_PLL2_PFD_FREQ_MAX			(259 * HZ_PER_MHZ)
#define AD9523_PLL2_CHARGE_PUMP_NA_MIN			3500
#define AD9523_PLL2_CHARGE_PUMP_NA_MAX			(255 * 3500)

/* Helpers to avoid excess line breaks */
#define AD_IFE(_pde, _a, _b) ((cfg->_pde) ? _a : _b)
#define AD_IF(_pde, _a) AD_IFE(_pde, _a, 0)

enum outp_drv_mode {
	TRISTATE,
	LVPECL_8mA,
	LVDS_4mA,
	LVDS_7mA,
	HSTL0_16mA,
	HSTL1_8mA,
	CMOS_CONF1,
	CMOS_CONF2,
	CMOS_CONF3,
	CMOS_CONF4,
	CMOS_CONF5,
	CMOS_CONF6,
	CMOS_CONF7,
	CMOS_CONF8,
	CMOS_CONF9
};

/**
 * struct ad9523_channel_spec - Output channel configuration
 *
 * @channel_num: Output channel number.
 * @divider_output_invert_en: Invert the polarity of the output clock.
 * @driver_mode: Output driver mode (logic level family).
 * @label: Optional channel label.
 * @always_on: Keep the output running without consumers (clock provider).
 */

struct ad9523_channel_spec {
	unsigned int channel_num;
	bool divider_output_invert_en;
	enum outp_drv_mode driver_mode;
	const char *label;
	bool always_on;
};

enum rpole2_resistor {
	RPOLE2_900_OHM,
	RPOLE2_450_OHM,
	RPOLE2_300_OHM,
	RPOLE2_225_OHM,
};

enum rzero_resistor {
	RZERO_3250_OHM,
	RZERO_2750_OHM,
	RZERO_2250_OHM,
	RZERO_2100_OHM,
	RZERO_3000_OHM,
	RZERO_2500_OHM,
	RZERO_2000_OHM,
	RZERO_1850_OHM,
};

enum cpole1_capacitor {
	CPOLE1_0_PF,
	CPOLE1_8_PF,
	CPOLE1_16_PF,
	CPOLE1_24_PF,
	_CPOLE1_24_PF, /* place holder */
	CPOLE1_32_PF,
	CPOLE1_40_PF,
	CPOLE1_48_PF,
};

/**
 * struct ad9523_config - device configuration
 *
 * @vcxo_freq: External VCXO frequency in Hz
 * @osc_in_diff_en: OSC differential/ single-ended input selection.
 * @osc_in_cmos_neg_inp_en: OSC single-ended neg./pos. input enable.
 * @pll2_charge_pump_current_nA: Magnitude of PLL2 charge pump current (nA).
 * @pll2_ndiv_a_cnt: PLL2 Feedback N-divider, A Counter, range 0..4.
 * @pll2_ndiv_b_cnt: PLL2 Feedback N-divider, B Counter, range 0..63.
 * @pll2_freq_doubler_en: PLL2 frequency doubler enable.
 * @pll2_r2_div: PLL2 R2 divider, range 0..31.
 * @pll2_vco_div_m1: VCO1 divider, range 3..5.
 * @pll2_vco_div_m2: VCO2 divider, range 3..5.
 * @rpole2: PLL2 loop filter Rpole resistor value.
 * @rzero: PLL2 loop filter Rzero resistor value.
 * @cpole1: PLL2 loop filter Cpole capacitor value.
 * @rzero_bypass_en: PLL2 loop filter Rzero bypass enable.
 * @num_channels: Array size of struct ad9523_channel_spec.
 * @channels: Pointer to channel array.
 */

struct ad9523_config {
	unsigned long vcxo_freq;

	/* Differential/ Single-Ended Input Configuration */
	bool osc_in_diff_en;

	/*
	 * Valid if differential input disabled
	 * if false defaults to pos input
	 */
	bool osc_in_cmos_neg_inp_en;

	/* PLL2 Setting */
	unsigned int pll2_charge_pump_current_nA;
	unsigned char pll2_ndiv_a_cnt;
	unsigned char pll2_ndiv_b_cnt;
	bool pll2_freq_doubler_en;
	unsigned char pll2_r2_div;
	unsigned char pll2_vco_div_m1; /* 3..5 */
	unsigned char pll2_vco_div_m2; /* 3..5 */

	/* Loop Filter PLL2 */
	enum rpole2_resistor rpole2;
	enum rzero_resistor rzero;
	enum cpole1_capacitor cpole1;
	bool rzero_bypass_en;

	/* Output Channel Configuration */
	int num_channels;
	struct ad9523_channel_spec *channels;
};

enum {
	AD9523_STAT_PLL1_LD,
	AD9523_STAT_PLL2_LD,
	AD9523_STAT_REFA,
	AD9523_STAT_REFB,
	AD9523_STAT_REF_TEST,
	AD9523_STAT_VCXO,
	AD9523_STAT_PLL2_FB_CLK,
	AD9523_STAT_PLL2_REF_CLK,
	AD9523_SYNC,
	AD9523_EEPROM,
};

enum {
	AD9523_VCO1,
	AD9523_VCO2,
	AD9523_VCXO,
	AD9523_NUM_CLK_SRC,
};

struct ad9523_clk {
	struct clk_hw hw;
	struct iio_dev *indio_dev;
	const struct iio_chan_spec *chan;
};

#define to_ad9523_clk(_hw)	container_of(_hw, struct ad9523_clk, hw)

struct ad9523_state {
	struct spi_device		*spi;
	struct ad9523_config		cfg;
	struct iio_chan_spec		ad9523_channels[AD9523_NUM_CHAN];
	struct ad9523_clk		clks[AD9523_NUM_CHAN];
	struct gpio_desc		*pwrdown_gpio;
	struct gpio_desc		*reset_gpio;
	struct gpio_desc		*sync_gpio;

	unsigned long		vcxo_freq;
	unsigned long		vco_freq;
	unsigned long		vco_out_freq[AD9523_NUM_CLK_SRC];
	unsigned char		vco_out_map[AD9523_NUM_CHAN];
	const char		*labels[AD9523_NUM_CHAN];

	/*
	 * Lock for accessing device registers. Some operations require
	 * multiple consecutive R/W operations, during which the device
	 * shouldn't be interrupted.  The buffers are also shared across
	 * all operations so need to be protected on stand alone reads and
	 * writes.
	 */
	struct mutex		lock;

	/*
	 * DMA (thus cache coherency maintenance) may require that
	 * transfer buffers live in their own cache lines.
	 */
	union {
		__be32 d32;
		u8 d8[4];
	} data[2] __aligned(IIO_DMA_MINALIGN);
};

static int ad9523_read(struct iio_dev *indio_dev, unsigned int addr)
{
	struct ad9523_state *st = iio_priv(indio_dev);
	int ret;

	/* We encode the register size 1..3 bytes into the register address.
	 * On transfer we get the size from the register datum, and make sure
	 * the result is properly aligned.
	 */

	struct spi_transfer t[] = {
		{
			.tx_buf = &st->data[0].d8[2],
			.len = 2,
		}, {
			.rx_buf = &st->data[1].d8[4 - AD9523_TRANSF_LEN(addr)],
			.len = AD9523_TRANSF_LEN(addr),
		},
	};

	st->data[0].d32 = cpu_to_be32(AD9523_READ |
				      AD9523_CNT(AD9523_TRANSF_LEN(addr)) |
				      AD9523_ADDR(addr));

	ret = spi_sync_transfer(st->spi, t, ARRAY_SIZE(t));
	if (ret < 0)
		dev_err(&indio_dev->dev, "read failed (%d)", ret);
	else
		ret = be32_to_cpu(st->data[1].d32) & (0xFFFFFF >>
				  (8 * (3 - AD9523_TRANSF_LEN(addr))));

	return ret;
};

static int ad9523_write(struct iio_dev *indio_dev,
		unsigned int addr, unsigned int val)
{
	struct ad9523_state *st = iio_priv(indio_dev);
	int ret;
	struct spi_transfer t[] = {
		{
			.tx_buf = &st->data[0].d8[2],
			.len = 2,
		}, {
			.tx_buf = &st->data[1].d8[4 - AD9523_TRANSF_LEN(addr)],
			.len = AD9523_TRANSF_LEN(addr),
		},
	};

	st->data[0].d32 = cpu_to_be32(AD9523_WRITE |
				      AD9523_CNT(AD9523_TRANSF_LEN(addr)) |
				      AD9523_ADDR(addr));
	st->data[1].d32 = cpu_to_be32(val);

	ret = spi_sync_transfer(st->spi, t, ARRAY_SIZE(t));

	if (ret < 0)
		dev_err(&indio_dev->dev, "write failed (%d)", ret);

	return ret;
}

static int ad9523_io_update(struct iio_dev *indio_dev)
{
	return ad9523_write(indio_dev, AD9523_IO_UPDATE, AD9523_IO_UPDATE_EN);
}

static int ad9523_vco_out_map(struct iio_dev *indio_dev,
			      unsigned int ch, unsigned int out)
{
	struct ad9523_state *st = iio_priv(indio_dev);
	int ret;
	unsigned int mask;

	switch (ch) {
	case 0 ... 3:
		ret = ad9523_read(indio_dev, AD9523_PLL1_OUTPUT_CHANNEL_CTRL);
		if (ret < 0)
			break;
		mask = AD9523_PLL1_OUTP_CH_CTRL_VCXO_SRC_SEL_CH0 << ch;
		if (out) {
			ret |= mask;
			out = 2;
		} else {
			ret &= ~mask;
		}
		ret = ad9523_write(indio_dev,
				   AD9523_PLL1_OUTPUT_CHANNEL_CTRL, ret);
		break;
	case 4 ... 6:
		ret = ad9523_read(indio_dev, AD9523_PLL1_OUTPUT_CTRL);
		if (ret < 0)
			break;
		mask = AD9523_PLL1_OUTP_CTRL_VCO_DIV_SEL_CH4_M2 << (ch - 4);
		if (out)
			ret |= mask;
		else
			ret &= ~mask;
		ret = ad9523_write(indio_dev, AD9523_PLL1_OUTPUT_CTRL, ret);
		break;
	case 7 ... 9:
		ret = ad9523_read(indio_dev, AD9523_PLL1_OUTPUT_CHANNEL_CTRL);
		if (ret < 0)
			break;
		mask = AD9523_PLL1_OUTP_CH_CTRL_VCO_DIV_SEL_CH7_M2 << (ch - 7);
		if (out)
			ret |= mask;
		else
			ret &= ~mask;
		ret = ad9523_write(indio_dev,
				   AD9523_PLL1_OUTPUT_CHANNEL_CTRL, ret);
		break;
	default:
		return 0;
	}

	st->vco_out_map[ch] = out;

	return ret;
}

static unsigned int ad9523_chan_div(struct ad9523_state *st, unsigned int src,
				    unsigned long freq)
{
	return clamp(st->vco_out_freq[src] / freq, 1, 1024);
}

static unsigned long ad9523_chan_freq(struct ad9523_state *st, unsigned int src,
				      unsigned long freq)
{
	return st->vco_out_freq[src] / ad9523_chan_div(st, src, freq);
}

static bool ad9523_use_alt_clk_src(struct ad9523_state *st, unsigned int ch,
				   unsigned long freq)
{
	long tmp1, tmp2;

	switch (ch) {
	case 0 ... 3:
		return freq == st->vco_out_freq[AD9523_VCXO];
	case 4 ... 9:
		/* M2 is powered down, so it can't be used */
		if (!st->vco_out_freq[AD9523_VCO2])
			return false;

		/* Use M2 only if the output gets closer to the requested rate */
		tmp1 = abs_diff(ad9523_chan_freq(st, AD9523_VCO1, freq), freq);
		tmp2 = abs_diff(ad9523_chan_freq(st, AD9523_VCO2, freq), freq);
		return tmp2 < tmp1;
	default:
		return false;
	}
}

static int ad9523_set_clock_provider(struct iio_dev *indio_dev,
				     unsigned int ch, unsigned long freq)
{
	struct ad9523_state *st = iio_priv(indio_dev);

	/* Ch 10..13: No action required, return success */
	if (ch > 9)
		return 0;

	return ad9523_vco_out_map(indio_dev, ch,
				  ad9523_use_alt_clk_src(st, ch, freq));
}

static int ad9523_store_eeprom(struct iio_dev *indio_dev)
{
	int ret, tmp;

	ret = ad9523_write(indio_dev, AD9523_EEPROM_CTRL1,
			   AD9523_EEPROM_CTRL1_EEPROM_WRITE_PROT_DIS);
	if (ret < 0)
		return ret;
	ret = ad9523_write(indio_dev, AD9523_EEPROM_CTRL2,
			   AD9523_EEPROM_CTRL2_REG2EEPROM);
	if (ret < 0)
		return ret;

	tmp = 4;
	do {
		msleep(20);
		ret = ad9523_read(indio_dev,
				  AD9523_EEPROM_DATA_XFER_STATUS);
		if (ret < 0)
			return ret;
	} while ((ret & AD9523_EEPROM_DATA_XFER_IN_PROGRESS) && tmp--);

	ret = ad9523_write(indio_dev, AD9523_EEPROM_CTRL1, 0);
	if (ret < 0)
		return ret;

	ret = ad9523_read(indio_dev, AD9523_EEPROM_ERROR_READBACK);
	if (ret < 0)
		return ret;

	if (ret & AD9523_EEPROM_ERROR_READBACK_FAIL) {
		dev_err(&indio_dev->dev, "Verify EEPROM failed");
		ret = -EIO;
	}

	return ret;
}

static int ad9523_sync(struct iio_dev *indio_dev)
{
	int ret, tmp;

	ret = ad9523_read(indio_dev, AD9523_STATUS_SIGNALS);
	if (ret < 0)
		return ret;

	tmp = ret;
	tmp |= AD9523_STATUS_SIGNALS_SYNC_MAN_CTRL;

	ret = ad9523_write(indio_dev, AD9523_STATUS_SIGNALS, tmp);
	if (ret < 0)
		return ret;

	ad9523_io_update(indio_dev);
	tmp &= ~AD9523_STATUS_SIGNALS_SYNC_MAN_CTRL;

	ret = ad9523_write(indio_dev, AD9523_STATUS_SIGNALS, tmp);
	if (ret < 0)
		return ret;

	return ad9523_io_update(indio_dev);
}

static ssize_t ad9523_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t len)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct iio_dev_attr *this_attr = to_iio_dev_attr(attr);
	struct ad9523_state *st = iio_priv(indio_dev);
	bool state;
	int ret;

	ret = kstrtobool(buf, &state);
	if (ret < 0)
		return ret;

	if (!state)
		return len;

	mutex_lock(&st->lock);
	switch ((u32)this_attr->address) {
	case AD9523_SYNC:
		ret = ad9523_sync(indio_dev);
		break;
	case AD9523_EEPROM:
		ret = ad9523_store_eeprom(indio_dev);
		break;
	default:
		ret = -ENODEV;
	}
	mutex_unlock(&st->lock);

	return ret ? ret : len;
}

static ssize_t ad9523_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct iio_dev_attr *this_attr = to_iio_dev_attr(attr);
	struct ad9523_state *st = iio_priv(indio_dev);
	int ret;

	mutex_lock(&st->lock);
	ret = ad9523_read(indio_dev, AD9523_READBACK_0);
	if (ret >= 0) {
		ret = sysfs_emit(buf, "%d\n", !!(ret & (1 <<
			(u32)this_attr->address)));
	}
	mutex_unlock(&st->lock);

	return ret;
}

static IIO_DEVICE_ATTR(pll1_locked, 0444, ad9523_show, NULL,
		       AD9523_STAT_PLL1_LD);

static IIO_DEVICE_ATTR(pll2_locked, 0444, ad9523_show, NULL,
		       AD9523_STAT_PLL2_LD);

static IIO_DEVICE_ATTR(pll1_reference_clk_a_present, 0444, ad9523_show, NULL,
		       AD9523_STAT_REFA);

static IIO_DEVICE_ATTR(pll1_reference_clk_b_present, 0444, ad9523_show, NULL,
		       AD9523_STAT_REFB);

static IIO_DEVICE_ATTR(pll1_reference_clk_test_present, 0444, ad9523_show, NULL,
		       AD9523_STAT_REF_TEST);

static IIO_DEVICE_ATTR(vcxo_clk_present, 0444, ad9523_show, NULL,
		       AD9523_STAT_VCXO);

static IIO_DEVICE_ATTR(pll2_feedback_clk_present, 0444, ad9523_show, NULL,
		       AD9523_STAT_PLL2_FB_CLK);

static IIO_DEVICE_ATTR(pll2_reference_clk_present, 0444, ad9523_show, NULL,
		       AD9523_STAT_PLL2_REF_CLK);

static IIO_DEVICE_ATTR(sync_dividers, 0200, NULL, ad9523_store,
		       AD9523_SYNC);

static IIO_DEVICE_ATTR(store_eeprom, 0200, NULL, ad9523_store,
		       AD9523_EEPROM);

static struct attribute *ad9523_attributes[] = {
	&iio_dev_attr_sync_dividers.dev_attr.attr,
	&iio_dev_attr_store_eeprom.dev_attr.attr,
	&iio_dev_attr_pll2_feedback_clk_present.dev_attr.attr,
	&iio_dev_attr_pll2_reference_clk_present.dev_attr.attr,
	&iio_dev_attr_pll1_reference_clk_a_present.dev_attr.attr,
	&iio_dev_attr_pll1_reference_clk_b_present.dev_attr.attr,
	&iio_dev_attr_pll1_reference_clk_test_present.dev_attr.attr,
	&iio_dev_attr_vcxo_clk_present.dev_attr.attr,
	&iio_dev_attr_pll1_locked.dev_attr.attr,
	&iio_dev_attr_pll2_locked.dev_attr.attr,
	NULL,
};

static const struct attribute_group ad9523_attribute_group = {
	.attrs = ad9523_attributes,
};

static int ad9523_read_raw(struct iio_dev *indio_dev,
			   struct iio_chan_spec const *chan,
			   int *val,
			   int *val2,
			   long m)
{
	struct ad9523_state *st = iio_priv(indio_dev);
	unsigned int code;
	int ret;

	mutex_lock(&st->lock);
	ret = ad9523_read(indio_dev, AD9523_CHANNEL_CLOCK_DIST(chan->channel));
	mutex_unlock(&st->lock);

	if (ret < 0)
		return ret;

	switch (m) {
	case IIO_CHAN_INFO_RAW:
		*val = !(ret & AD9523_CLK_DIST_PWR_DOWN_EN);
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_FREQUENCY:
		*val = st->vco_out_freq[st->vco_out_map[chan->channel]] /
			AD9523_CLK_DIST_DIV_REV(ret);
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_PHASE:
		code = (AD9523_CLK_DIST_DIV_PHASE_REV(ret) * 3141592) /
			AD9523_CLK_DIST_DIV_REV(ret);
		*val = code / 1000000;
		*val2 = code % 1000000;
		return IIO_VAL_INT_PLUS_MICRO;
	default:
		return -EINVAL;
	}
};

static int ad9523_write_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan,
			    int val,
			    int val2,
			    long mask)
{
	struct ad9523_state *st = iio_priv(indio_dev);
	unsigned int reg;
	int ret, tmp, code;

	mutex_lock(&st->lock);
	ret = ad9523_read(indio_dev, AD9523_CHANNEL_CLOCK_DIST(chan->channel));
	if (ret < 0)
		goto out;

	reg = ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		if (val)
			reg &= ~AD9523_CLK_DIST_PWR_DOWN_EN;
		else
			reg |= AD9523_CLK_DIST_PWR_DOWN_EN;
		break;
	case IIO_CHAN_INFO_FREQUENCY:
		if (val <= 0) {
			ret = -EINVAL;
			goto out;
		}
		ret = ad9523_set_clock_provider(indio_dev, chan->channel, val);
		if (ret < 0)
			goto out;
		tmp = ad9523_chan_div(st, st->vco_out_map[chan->channel], val);
		reg &= ~(0x3FF << 8);
		reg |= AD9523_CLK_DIST_DIV(tmp);
		break;
	case IIO_CHAN_INFO_PHASE:
		code = val * 1000000 + val2 % 1000000;
		tmp = (code * AD9523_CLK_DIST_DIV_REV(ret)) / 3141592;
		tmp = clamp(tmp, 0, 63);
		reg &= ~AD9523_CLK_DIST_DIV_PHASE(~0);
		reg |= AD9523_CLK_DIST_DIV_PHASE(tmp);
		break;
	default:
		ret = -EINVAL;
		goto out;
	}

	ret = ad9523_write(indio_dev, AD9523_CHANNEL_CLOCK_DIST(chan->channel),
			   reg);
	if (ret < 0)
		goto out;

	ad9523_io_update(indio_dev);
out:
	mutex_unlock(&st->lock);
	return ret;
}

static int ad9523_reg_access(struct iio_dev *indio_dev,
			      unsigned int reg, unsigned int writeval,
			      unsigned int *readval)
{
	struct ad9523_state *st = iio_priv(indio_dev);
	int ret;

	mutex_lock(&st->lock);
	if (readval == NULL) {
		ret = ad9523_write(indio_dev, reg | AD9523_R1B, writeval);
		ad9523_io_update(indio_dev);
	} else {
		ret = ad9523_read(indio_dev, reg | AD9523_R1B);
		if (ret < 0)
			goto out_unlock;
		*readval = ret;
		ret = 0;
	}

out_unlock:
	mutex_unlock(&st->lock);

	return ret;
}

static int ad9523_read_label(struct iio_dev *indio_dev,
			     struct iio_chan_spec const *chan, char *label)
{
	struct ad9523_state *st = iio_priv(indio_dev);

	if (!st->labels[chan->channel])
		return -ENOENT;

	return sysfs_emit(label, "%s\n", st->labels[chan->channel]);
}

static const struct iio_info ad9523_info = {
	.read_raw = &ad9523_read_raw,
	.write_raw = &ad9523_write_raw,
	.read_label = &ad9523_read_label,
	.debugfs_reg_access = &ad9523_reg_access,
	.attrs = &ad9523_attribute_group,
};

static int ad9523_clk_prepare(struct clk_hw *hw)
{
	struct ad9523_clk *clk = to_ad9523_clk(hw);

	return ad9523_write_raw(clk->indio_dev, clk->chan, 1, 0,
				IIO_CHAN_INFO_RAW);
}

static void ad9523_clk_unprepare(struct clk_hw *hw)
{
	struct ad9523_clk *clk = to_ad9523_clk(hw);

	ad9523_write_raw(clk->indio_dev, clk->chan, 0, 0, IIO_CHAN_INFO_RAW);
}

static unsigned long ad9523_clk_recalc_rate(struct clk_hw *hw,
					    unsigned long parent_rate)
{
	struct ad9523_clk *clk = to_ad9523_clk(hw);
	int ret, val;

	ret = ad9523_read_raw(clk->indio_dev, clk->chan, &val, NULL,
			      IIO_CHAN_INFO_FREQUENCY);
	if (ret < 0)
		return 0;

	return val;
}

static int ad9523_clk_determine_rate(struct clk_hw *hw,
				     struct clk_rate_request *req)
{
	struct ad9523_clk *clk = to_ad9523_clk(hw);
	struct ad9523_state *st = iio_priv(clk->indio_dev);
	unsigned int ch = clk->chan->channel;
	unsigned int src;

	if (!req->rate)
		return -EINVAL;

	src = AD9523_VCO1;
	if (ad9523_use_alt_clk_src(st, ch, req->rate))
		src = ch < 4 ? AD9523_VCXO : AD9523_VCO2;

	req->rate = ad9523_chan_freq(st, src, req->rate);

	return 0;
}

static int ad9523_clk_set_rate(struct clk_hw *hw, unsigned long rate,
			       unsigned long parent_rate)
{
	struct ad9523_clk *clk = to_ad9523_clk(hw);

	return ad9523_write_raw(clk->indio_dev, clk->chan, rate, 0,
				IIO_CHAN_INFO_FREQUENCY);
}

static const struct clk_ops ad9523_clk_ops = {
	.prepare = ad9523_clk_prepare,
	.unprepare = ad9523_clk_unprepare,
	.recalc_rate = ad9523_clk_recalc_rate,
	.determine_rate = ad9523_clk_determine_rate,
	.set_rate = ad9523_clk_set_rate,
};

static int ad9523_clk_register(struct iio_dev *indio_dev)
{
	struct ad9523_state *st = iio_priv(indio_dev);
	const char *names[AD9523_NUM_CHAN] = { };
	struct clk_hw_onecell_data *clk_data;
	struct ad9523_config *cfg = &st->cfg;
	struct device *dev = &st->spi->dev;
	int ret;

	clk_data = devm_kzalloc(dev, struct_size(clk_data, hws, AD9523_NUM_CHAN),
				GFP_KERNEL);
	if (!clk_data)
		return -ENOMEM;

	clk_data->num = AD9523_NUM_CHAN;
	for (unsigned int i = 0; i < AD9523_NUM_CHAN; i++)
		clk_data->hws[i] = ERR_PTR(-ENOENT);

	device_property_read_string_array(dev, "clock-output-names", names,
					  ARRAY_SIZE(names));

	for (unsigned int i = 0; i < cfg->num_channels; i++) {
		struct ad9523_channel_spec *chan = &cfg->channels[i];
		unsigned int num = chan->channel_num;
		struct ad9523_clk *clk = &st->clks[num];
		struct clk_init_data init = { };

		init.name = names[num];
		if (!init.name) {
			init.name = devm_kasprintf(dev, GFP_KERNEL, "%s_out%u",
						   dev_name(dev), num);
			if (!init.name)
				return -ENOMEM;
		}

		init.ops = &ad9523_clk_ops;
		if (chan->always_on)
			init.flags = CLK_IS_CRITICAL;

		clk->indio_dev = indio_dev;
		clk->chan = &st->ad9523_channels[i];
		clk->hw.init = &init;

		ret = devm_clk_hw_register(dev, &clk->hw);
		if (ret)
			return dev_err_probe(dev, ret,
					     "Failed to register output %u clock\n",
					     num);

		clk_data->hws[num] = &clk->hw;
	}

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, clk_data);
}

static int ad9523_setup(struct iio_dev *indio_dev)
{
	struct ad9523_state *st = iio_priv(indio_dev);
	struct ad9523_config *cfg = &st->cfg;
	struct ad9523_channel_spec *chan;
	unsigned long active_mask = 0;
	int ret, i;

	ret = ad9523_write(indio_dev, AD9523_SERIAL_PORT_CONFIG,
			   AD9523_SER_CONF_SOFT_RESET |
			  (st->spi->mode & SPI_3WIRE ? 0 :
			  AD9523_SER_CONF_SDO_ACTIVE));
	if (ret < 0)
		return ret;

	ret = ad9523_write(indio_dev, AD9523_READBACK_CTRL,
			  AD9523_READBACK_CTRL_READ_BUFFERED);
	if (ret < 0)
		return ret;

	ret = ad9523_io_update(indio_dev);
	if (ret < 0)
		return ret;

	/*
	 * PLL1 Setup: only single loop mode is supported, so PLL1 is bypassed
	 * and OSC_IN directly feeds PLL2. The rest of PLL1 is left at its
	 * reset values as it is not used.
	 */
	ret = ad9523_write(indio_dev, AD9523_PLL1_CHARGE_PUMP_CTRL,
			   AD9523_PLL1_CHARGE_PUMP_TRISTATE);
	if (ret < 0)
		return ret;

	ret = ad9523_write(indio_dev, AD9523_PLL1_INPUT_RECEIVERS_CTRL,
		AD9523_PLL1_REFA_REFB_PWR_CTRL_EN |
		AD_IF(osc_in_diff_en, AD9523_PLL1_OSC_IN_DIFF_EN) |
		AD_IF(osc_in_cmos_neg_inp_en,
		      AD9523_PLL1_OSC_IN_CMOS_NEG_INP_EN));
	if (ret < 0)
		return ret;

	ret = ad9523_write(indio_dev, AD9523_PLL1_REF_CTRL,
			   AD9523_PLL1_BYPASS_FEEDBACK_DIV_EN |
			   AD9523_PLL1_ZERO_DELAY_MODE_INT);
	if (ret < 0)
		return ret;

	/*
	 * PLL2 Setup
	 */

	ret = ad9523_write(indio_dev, AD9523_PLL2_CHARGE_PUMP,
		AD9523_PLL2_CHARGE_PUMP_CURRENT_nA(cfg->pll2_charge_pump_current_nA));
	if (ret < 0)
		return ret;

	ret = ad9523_write(indio_dev, AD9523_PLL2_FEEDBACK_DIVIDER_AB,
		AD9523_PLL2_FB_NDIV_A_CNT(cfg->pll2_ndiv_a_cnt) |
		AD9523_PLL2_FB_NDIV_B_CNT(cfg->pll2_ndiv_b_cnt));
	if (ret < 0)
		return ret;

	ret = ad9523_write(indio_dev, AD9523_PLL2_CTRL,
		AD9523_PLL2_CHARGE_PUMP_MODE_NORMAL |
		AD9523_PLL2_BACKLASH_CTRL_EN |
		AD_IF(pll2_freq_doubler_en, AD9523_PLL2_FREQ_DOUBLER_EN));
	if (ret < 0)
		return ret;

	st->vco_freq = div_u64((unsigned long long)cfg->vcxo_freq *
			       (cfg->pll2_freq_doubler_en ? 2 : 1) *
			       AD9523_PLL2_FB_NDIV(cfg->pll2_ndiv_a_cnt,
						   cfg->pll2_ndiv_b_cnt),
			       cfg->pll2_r2_div);

	ret = ad9523_write(indio_dev, AD9523_PLL2_VCO_CTRL,
		AD9523_PLL2_VCO_CALIBRATE);
	if (ret < 0)
		return ret;

	ret = ad9523_write(indio_dev, AD9523_PLL2_VCO_DIVIDER,
		AD9523_PLL2_VCO_DIV_M1(cfg->pll2_vco_div_m1) |
		AD9523_PLL2_VCO_DIV_M2(cfg->pll2_vco_div_m2) |
		AD_IFE(pll2_vco_div_m1, 0,
		       AD9523_PLL2_VCO_DIV_M1_PWR_DOWN_EN) |
		AD_IFE(pll2_vco_div_m2, 0,
		       AD9523_PLL2_VCO_DIV_M2_PWR_DOWN_EN));
	if (ret < 0)
		return ret;

	if (cfg->pll2_vco_div_m1)
		st->vco_out_freq[AD9523_VCO1] =
			st->vco_freq / cfg->pll2_vco_div_m1;

	if (cfg->pll2_vco_div_m2)
		st->vco_out_freq[AD9523_VCO2] =
			st->vco_freq / cfg->pll2_vco_div_m2;

	st->vco_out_freq[AD9523_VCXO] = cfg->vcxo_freq;

	ret = ad9523_write(indio_dev, AD9523_PLL2_R2_DIVIDER,
		AD9523_PLL2_R2_DIVIDER_VAL(cfg->pll2_r2_div));
	if (ret < 0)
		return ret;

	ret = ad9523_write(indio_dev, AD9523_PLL2_LOOP_FILTER_CTRL,
		AD9523_PLL2_LOOP_FILTER_CPOLE1(cfg->cpole1) |
		AD9523_PLL2_LOOP_FILTER_RZERO(cfg->rzero) |
		AD9523_PLL2_LOOP_FILTER_RPOLE2(cfg->rpole2) |
		AD_IF(rzero_bypass_en,
		      AD9523_PLL2_LOOP_FILTER_RZERO_BYPASS_EN));
	if (ret < 0)
		return ret;

	for (i = 0; i < cfg->num_channels; i++) {
		chan = &cfg->channels[i];
		if (chan->channel_num < AD9523_NUM_CHAN) {
			__set_bit(chan->channel_num, &active_mask);
			/*
			 * The output starts powered down, with the divider and
			 * phase power-up defaults. They are set at runtime.
			 */
			ret = ad9523_write(indio_dev,
				AD9523_CHANNEL_CLOCK_DIST(chan->channel_num),
				AD9523_CLK_DIST_DRIVER_MODE(chan->driver_mode) |
				AD9523_CLK_DIST_DIV(32) |
				AD9523_CLK_DIST_DIV_PHASE(1) |
				(chan->divider_output_invert_en ?
					AD9523_CLK_DIST_INV_DIV_OUTPUT_EN : 0) |
				AD9523_CLK_DIST_PWR_DOWN_EN);
			if (ret < 0)
				return ret;

			ret = ad9523_vco_out_map(indio_dev, chan->channel_num, 0);
			if (ret < 0)
				return ret;

			st->ad9523_channels[i].type = IIO_ALTVOLTAGE;
			st->ad9523_channels[i].output = 1;
			st->ad9523_channels[i].indexed = 1;
			st->ad9523_channels[i].channel = chan->channel_num;
			st->labels[chan->channel_num] = chan->label;
			st->ad9523_channels[i].info_mask_separate =
				BIT(IIO_CHAN_INFO_RAW) |
				BIT(IIO_CHAN_INFO_PHASE) |
				BIT(IIO_CHAN_INFO_FREQUENCY);
		}
	}

	for_each_clear_bit(i, &active_mask, AD9523_NUM_CHAN) {
		ret = ad9523_write(indio_dev,
			     AD9523_CHANNEL_CLOCK_DIST(i),
			     AD9523_CLK_DIST_DRIVER_MODE(TRISTATE) |
			     AD9523_CLK_DIST_PWR_DOWN_EN);
		if (ret < 0)
			return ret;
	}

	ret = ad9523_write(indio_dev, AD9523_POWER_DOWN_CTRL, 0);
	if (ret < 0)
		return ret;

	ret = ad9523_write(indio_dev, AD9523_STATUS_SIGNALS,
			   AD9523_STATUS_MONITOR_01_PLL12_LOCKED);
	if (ret < 0)
		return ret;

	ret = ad9523_io_update(indio_dev);
	if (ret < 0)
		return ret;

	return 0;
}

static bool ad9523_pll2_n_div_valid(u64 n)
{
	/* N = 4 * B + A, with the A and B counter constraints from Table 45 */
	switch (n) {
	case 12:
	case 16 ... 17:
	case 20 ... 22:
	case 24 ... 26:
	case 28 ... 255:
		return true;
	default:
		return false;
	}
}

static int ad9523_pll2_calc_dividers(struct device *dev,
				     struct ad9523_config *cfg)
{
	u32 m1_freq, m2_freq = 0, r2 = 1;
	u64 vco_freq, ref_freq, n, rem;
	unsigned int m;
	int ret;

	ret = device_property_read_u32(dev, "adi,pll2-m1-frequency-hz", &m1_freq);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to read adi,pll2-m1-frequency-hz\n");

	/*
	 * The M1 divider is 3, 4 or 5 and the resulting VCO frequency ranges
	 * do not overlap, so both are given by the M1 frequency.
	 */
	for (m = 3; m <= 5; m++) {
		vco_freq = (u64)m1_freq * m;
		if (vco_freq >= AD9523_VCO_FREQ_MIN && vco_freq <= AD9523_VCO_FREQ_MAX)
			break;
	}

	if (m > 5)
		return dev_err_probe(dev, -EINVAL,
				     "Invalid M1 frequency: %u Hz\n", m1_freq);

	cfg->pll2_vco_div_m1 = m;

	/* If not given, M2 stays at 0, which powers it down */
	device_property_read_u32(dev, "adi,pll2-m2-frequency-hz", &m2_freq);
	if (m2_freq) {
		n = div64_u64_rem(vco_freq, m2_freq, &rem);
		if (rem || n < 3 || n > 5)
			return dev_err_probe(dev, -EINVAL,
					     "Invalid M2 frequency: %u Hz\n",
					     m2_freq);

		cfg->pll2_vco_div_m2 = n;
	}

	ref_freq = cfg->vcxo_freq;
	if (device_property_read_bool(dev, "adi,pll2-reference-doubler-enable")) {
		ref_freq *= 2;
		/* The doubler output must not exceed the maximum PFD frequency */
		if (ref_freq > AD9523_PLL2_PFD_FREQ_MAX)
			return dev_err_probe(dev, -EINVAL,
					     "OSC_IN too fast for the doubler\n");

		cfg->pll2_freq_doubler_en = true;
	}

	device_property_read_u32(dev, "adi,pll2-reference-div-factor", &r2);
	if (!r2 || r2 > 31)
		return dev_err_probe(dev, -EINVAL,
				     "Invalid PLL2 reference divider: %u\n", r2);

	/* f_pfd = f_ref / R2 */
	if (ref_freq > (u64)AD9523_PLL2_PFD_FREQ_MAX * r2)
		return dev_err_probe(dev, -EINVAL,
				     "PLL2 PFD frequency too high\n");

	/* PLL2 is integer-N: f_vco = f_pfd * N, so N = f_vco * R2 / f_ref */
	n = div64_u64_rem(vco_freq * r2, ref_freq, &rem);
	if (rem || !ad9523_pll2_n_div_valid(n))
		return dev_err_probe(dev, -EINVAL,
				     "No valid PLL2 feedback divider for a %llu Hz VCO\n",
				     vco_freq);

	cfg->pll2_r2_div = r2;
	cfg->pll2_ndiv_a_cnt = n % 4;
	cfg->pll2_ndiv_b_cnt = n / 4;

	return 0;
}

static const u16 ad9523_rpole2_ohms[] = {
	[RPOLE2_900_OHM] = 900,
	[RPOLE2_450_OHM] = 450,
	[RPOLE2_300_OHM] = 300,
	[RPOLE2_225_OHM] = 225,
};

static const u16 ad9523_rzero_ohms[] = {
	[RZERO_3250_OHM] = 3250,
	[RZERO_2750_OHM] = 2750,
	[RZERO_2250_OHM] = 2250,
	[RZERO_2100_OHM] = 2100,
	[RZERO_3000_OHM] = 3000,
	[RZERO_2500_OHM] = 2500,
	[RZERO_2000_OHM] = 2000,
	[RZERO_1850_OHM] = 1850,
};

static const u16 ad9523_cpole1_pf[] = {
	[CPOLE1_0_PF] = 0,
	[CPOLE1_8_PF] = 8,
	[CPOLE1_16_PF] = 16,
	[CPOLE1_24_PF] = 24,
	[_CPOLE1_24_PF] = 24,
	[CPOLE1_32_PF] = 32,
	[CPOLE1_40_PF] = 40,
	[CPOLE1_48_PF] = 48,
};

static int ad9523_lookup_loop_filter(struct device *dev, const char *prop,
				     const u16 *table, unsigned int size,
				     u32 val)
{
	for (unsigned int i = 0; i < size; i++) {
		if (table[i] == val)
			return i;
	}

	return dev_err_probe(dev, -EINVAL, "Invalid %s: %u\n", prop, val);
}

static int ad9523_parse_loop_filter(struct device *dev,
				    struct ad9523_config *cfg)
{
	u32 rzero = 3250, rpole2 = 900, cpole1 = 0;
	int ret;

	device_property_read_u32(dev, "adi,pll2-loop-filter-rzero-ohms", &rzero);
	device_property_read_u32(dev, "adi,pll2-loop-filter-rpole2-ohms", &rpole2);
	device_property_read_u32(dev, "adi,pll2-loop-filter-cpole1-picofarads",
				 &cpole1);

	/* 0 ohms means the internal zero resistor is bypassed */
	if (!rzero) {
		cfg->rzero_bypass_en = true;
	} else {
		ret = ad9523_lookup_loop_filter(dev, "PLL2 loop filter rzero",
						ad9523_rzero_ohms,
						ARRAY_SIZE(ad9523_rzero_ohms),
						rzero);
		if (ret < 0)
			return ret;

		cfg->rzero = ret;
	}

	ret = ad9523_lookup_loop_filter(dev, "PLL2 loop filter rpole2",
					ad9523_rpole2_ohms,
					ARRAY_SIZE(ad9523_rpole2_ohms), rpole2);
	if (ret < 0)
		return ret;

	cfg->rpole2 = ret;

	ret = ad9523_lookup_loop_filter(dev, "PLL2 loop filter cpole1",
					ad9523_cpole1_pf,
					ARRAY_SIZE(ad9523_cpole1_pf), cpole1);
	if (ret < 0)
		return ret;

	cfg->cpole1 = ret;

	return 0;
}

static int ad9523_parse_channels(struct device *dev, struct ad9523_config *cfg)
{
	/* In enum outp_drv_mode order, starting at LVPECL_8mA */
	static const char * const drv_modes[] = {
		"lvpecl-8ma", "lvds-3.5ma", "lvds-7ma", "hstl0-16ma", "hstl1-8ma",
		"cmos-true-true", "cmos-true-complement", "cmos-true-hiz",
		"cmos-hiz-true", "cmos-hiz-hiz", "cmos-complement-complement",
		"cmos-complement-true", "cmos-complement-hiz",
		"cmos-hiz-complement",
	};
	struct ad9523_channel_spec *chan;
	unsigned long mask = 0;
	unsigned int i = 0;
	int ret;

	cfg->num_channels = device_get_child_node_count(dev);
	if (!cfg->num_channels)
		return dev_err_probe(dev, -EINVAL, "No output channels\n");

	cfg->channels = devm_kcalloc(dev, cfg->num_channels,
				     sizeof(*cfg->channels), GFP_KERNEL);
	if (!cfg->channels)
		return -ENOMEM;

	device_for_each_child_node_scoped(dev, child) {
		chan = &cfg->channels[i++];

		ret = fwnode_property_read_u32(child, "reg", &chan->channel_num);
		if (ret)
			return dev_err_probe(dev, ret,
					     "Failed to read channel reg\n");

		if (chan->channel_num >= AD9523_NUM_CHAN ||
		    __test_and_set_bit(chan->channel_num, &mask))
			return dev_err_probe(dev, -EINVAL,
					     "Invalid or duplicated channel %u\n",
					     chan->channel_num);

		ret = fwnode_property_match_property_string(child,
							    "adi,driver-mode",
							    drv_modes,
							    ARRAY_SIZE(drv_modes));
		if (ret < 0)
			return dev_err_probe(dev, ret,
					     "Invalid or missing channel %u driver mode\n",
					     chan->channel_num);

		chan->driver_mode = LVPECL_8mA + ret;

		if (fwnode_property_read_bool(child, "adi,divider-output-invert-enable"))
			chan->divider_output_invert_en = true;

		fwnode_property_read_string(child, "label", &chan->label);
		chan->always_on = fwnode_property_read_bool(child, "always-on");
	}

	return 0;
}

static int ad9523_parse_fw(struct device *dev, struct ad9523_state *st)
{
	static const char * const osc_in_modes[] = {
		"single-ended-positive", "single-ended-negative", "differential",
	};
	struct ad9523_config *cfg = &st->cfg;
	struct clk *clk;
	u32 val;
	int ret;

	clk = devm_clk_get_enabled(dev, "oscin");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk),
				     "Failed to get the oscin clock\n");

	cfg->vcxo_freq = clk_get_rate(clk);
	if (!cfg->vcxo_freq)
		return dev_err_probe(dev, -EINVAL, "Invalid oscin frequency\n");

	if (device_property_present(dev, "adi,oscin-mode")) {
		ret = device_property_match_property_string(dev, "adi,oscin-mode",
							    osc_in_modes,
							    ARRAY_SIZE(osc_in_modes));
		if (ret < 0)
			return dev_err_probe(dev, ret, "Invalid adi,oscin-mode\n");

		cfg->osc_in_cmos_neg_inp_en = ret == 1;
		cfg->osc_in_diff_en = ret == 2;
	}

	ret = device_property_read_u32(dev, "adi,pll2-charge-pump-current-nanoamp",
				       &val);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to read adi,pll2-charge-pump-current-nanoamp\n");

	if (val < AD9523_PLL2_CHARGE_PUMP_NA_MIN || val > AD9523_PLL2_CHARGE_PUMP_NA_MAX)
		return dev_err_probe(dev, -EINVAL,
				     "Invalid PLL2 charge pump current: %u nA\n", val);

	cfg->pll2_charge_pump_current_nA = val;

	ret = ad9523_pll2_calc_dividers(dev, cfg);
	if (ret)
		return ret;

	ret = ad9523_parse_loop_filter(dev, cfg);
	if (ret)
		return ret;

	return ad9523_parse_channels(dev, cfg);
}

static int ad9523_probe(struct spi_device *spi)
{
	static const char * const supplies[] = {
		"vdd3-pll", "vdd3-vco", "vdd3-ref", "vdd3-out", "vdd18-out",
	};
	struct device *dev = &spi->dev;
	struct iio_dev *indio_dev;
	struct ad9523_state *st;
	bool clk_provider;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*st));
	if (indio_dev == NULL)
		return -ENOMEM;

	st = iio_priv(indio_dev);

	mutex_init(&st->lock);

	ret = devm_regulator_bulk_get_enable(dev, ARRAY_SIZE(supplies),
					     supplies);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable supplies\n");

	clk_provider = device_property_present(dev, "#clock-cells");

	ret = ad9523_parse_fw(dev, st);
	if (ret)
		return ret;

	st->pwrdown_gpio = devm_gpiod_get_optional(dev, "powerdown",
						   GPIOD_OUT_LOW);
	if (IS_ERR(st->pwrdown_gpio))
		return PTR_ERR(st->pwrdown_gpio);

	st->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						 GPIOD_OUT_HIGH);
	if (IS_ERR(st->reset_gpio))
		return PTR_ERR(st->reset_gpio);

	if (st->reset_gpio) {
		udelay(1);
		gpiod_set_value_cansleep(st->reset_gpio, 0);
	}

	st->sync_gpio = devm_gpiod_get_optional(dev, "sync",
						GPIOD_OUT_LOW);
	if (IS_ERR(st->sync_gpio))
		return PTR_ERR(st->sync_gpio);

	st->spi = spi;

	indio_dev->name = spi_get_device_id(spi)->name;
	indio_dev->info = &ad9523_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = st->ad9523_channels;
	/*
	 * When used as a clock provider, the outputs are controlled through
	 * the clock framework only.
	 */
	if (!clk_provider)
		indio_dev->num_channels = st->cfg.num_channels;

	ret = ad9523_setup(indio_dev);
	if (ret < 0)
		return ret;

	if (clk_provider) {
		ret = ad9523_clk_register(indio_dev);
		if (ret)
			return ret;
	}

	ret = ad9523_sync(indio_dev);
	if (ret < 0)
		return ret;

	return devm_iio_device_register(dev, indio_dev);
}

static const struct spi_device_id ad9523_id[] = {
	{ .name = "ad9523-1" },
	{ }
};
MODULE_DEVICE_TABLE(spi, ad9523_id);

static const struct of_device_id ad9523_of_match[] = {
	{ .compatible = "adi,ad9523-1" },
	{ }
};
MODULE_DEVICE_TABLE(of, ad9523_of_match);

static struct spi_driver ad9523_driver = {
	.driver = {
		.name	= "ad9523",
		.of_match_table = ad9523_of_match,
	},
	.probe		= ad9523_probe,
	.id_table	= ad9523_id,
};
module_spi_driver(ad9523_driver);

MODULE_AUTHOR("Michael Hennerich <michael.hennerich@analog.com>");
MODULE_DESCRIPTION("Analog Devices AD9523 CLOCKDIST/PLL");
MODULE_LICENSE("GPL v2");
