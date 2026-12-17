// SPDX-License-Identifier: GPL-2.0-only
/*
 * Driver for the Skyworks Si3474 PoE PSE Controller
 *
 * Chip Architecture & Terminology:
 *
 * The Si3474 is a single-chip PoE PSE controller managing 8 physical power
 * delivery channels. Internally, it's structured into two logical "Quads".
 *
 * Quad 0: Manages physical channels ('ports' in datasheet) 0, 1, 2, 3
 * Quad 1: Manages physical channels ('ports' in datasheet) 4, 5, 6, 7
 *
 * Each Quad is accessed via a separate I2C address. The base address range is
 * set by hardware pins A1-A4, and the specific address selects Quad 0 (usually
 * the lower/even address) or Quad 1 (usually the higher/odd address).
 * See datasheet Table 2.2 for the address mapping.
 *
 * While the Quads manage channel-specific operations, the Si3474 package has
 * several resources shared across the entire chip:
 * - Single RESETb input pin.
 * - Single INTb output pin (signals interrupts from *either* Quad).
 * - Single OSS input pin (Emergency Shutdown).
 * - Global I2C Address (0x7F) used for firmware updates.
 * - Global status monitoring (Temperature, VDD/VPWR Undervoltage Lockout).
 *
 * Driver Architecture:
 *
 * To handle the mix of per-Quad access and shared resources correctly, this
 * driver treats the entire Si3474 package as one logical device. The driver
 * instance associated with the primary I2C address (Quad 0) takes ownership.
 * It discovers and manages the I2C client for the secondary address (Quad 1).
 * This primary instance handles shared resources like IRQ management and
 * registers a single PSE controller device representing all logical PIs.
 * Internal functions route I2C commands to the appropriate Quad's i2c_client
 * based on the target channel or PI.
 *
 * Terminology Mapping:
 *
 * - "PI" (Power Interface): Refers to the logical PSE port as defined by
 * IEEE 802.3 (typically corresponds to an RJ45 connector). This is the
 * `id` (0-7) used in the pse_controller_ops.
 * - "Channel": Refers to one of the 8 physical power control paths within
 * the Si3474 chip itself (hardware channels 0-7). This terminology is
 * used internally within the driver to avoid confusion with 'ports'.
 * - "Quad": One of the two internal 4-channel management units within the
 * Si3474, each accessed via its own I2C address.
 *
 * Relationship:
 * - A 2-Pair PoE PI uses 1 Channel.
 * - A 4-Pair PoE PI uses 2 Channels.
 *
 * ASCII Schematic:
 *
 * +-----------------------------------------------------+
 * |                    Si3474 Chip                      |
 * |                                                     |
 * | +---------------------+     +---------------------+ |
 * | |      Quad 0         |     |      Quad 1         | |
 * | | Channels 0, 1, 2, 3 |     | Channels 4, 5, 6, 7 | |
 * | +----------^----------+     +-------^-------------+ |
 * | I2C Addr 0 |                        | I2C Addr 1    |
 * |            +------------------------+               |
 * | (Primary Driver Instance) (Managed by Primary)      |
 * |                                                     |
 * | Shared Resources (affect whole chip):               |
 * |  - Single INTb Output -> Handled by Primary         |
 * |  - Single RESETb Input                              |
 * |  - Single OSS Input   -> Handled by Primary         |
 * |  - Global I2C Addr (0x7F) for Firmware Update       |
 * |  - Global Status (Temp, VDD/VPWR UVLO)              |
 * +-----------------------------------------------------+
 *        |   |   |   |        |   |   |   |
 *        Ch0 Ch1 Ch2 Ch3      Ch4 Ch5 Ch6 Ch7  (Physical Channels)
 *
 * Example Mapping (Logical PI to Physical Channel(s)):
 * * 2-Pair Mode (8 PIs):
 * PI 0 -> Ch 0
 * PI 1 -> Ch 1
 * ...
 * PI 7 -> Ch 7
 * * 4-Pair Mode (4 PIs):
 * PI 0 -> Ch 0 + Ch 1  (Managed via Quad 0 Addr)
 * PI 1 -> Ch 2 + Ch 3  (Managed via Quad 0 Addr)
 * PI 2 -> Ch 4 + Ch 5  (Managed via Quad 1 Addr)
 * PI 3 -> Ch 6 + Ch 7  (Managed via Quad 1 Addr)
 * (Note: Actual mapping depends on Device Tree and PORT_REMAP config)
 */

#include <linux/bitmap.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pse-pd/pse.h>

#define SI3474_MAX_CHANS 8

#define MANUFACTURER_ID 0x08
#define IC_ID 0x05
#define SI3474_DEVICE_ID (MANUFACTURER_ID << 3 | IC_ID)

/* Data sheet rev 0.5: RESETb pulse width (pin 44) and boot time (2.13) */
#define SI3474_RESET_PULSE_US 10
#define SI3474_BOOT_US (30 * USEC_PER_MSEC)

/* Port configuration registers, written once after a hard reset */
#define PORT_REMAP_REG 0x26
#define PORT_REMAP_IDENTITY 0xE4
#define POWER_ALLOCATION_REG 0x29
#define POWER_ALLOCATION_4P_MASK (BIT(7) | BIT(3))

/* Misc registers */
#define VENDOR_IC_ID_REG 0x1B
#define TEMPERATURE_REG 0x2C
#define FIRMWARE_REVISION_REG 0x41
#define CHIP_REVISION_REG 0x43

/* Interrupt registers */
#define INTERRUPT_REG 0x00
#define INTERRUPT_MASK_REG 0x01
#define POWER_EVENT_COR_REG 0x03
#define CLASS_DETECT_EVENT_COR_REG 0x05
#define DISCONNECT_PCUT_FAULT_COR_REG 0x07
#define ILIM_START_FAULT_COR_REG 0x09
#define SUPPLY_EVENT_COR_REG 0x0B
#define POWER_ON_FAULT_COR_REG 0x25

/* INTERRUPT and INTERRUPT_MASK bits */
#define INT_SUPPLY_EVENT BIT(7)
#define INT_START_EVENT BIT(6)
#define INT_P_I_FAULT BIT(5)
#define INT_CLASS_DONE BIT(4)
#define INT_DISCONNECT BIT(2)
#define INT_POWER_GOOD_CHANGE BIT(1)
#define INT_POWER_ENABLE_CHANGE BIT(0)

#define SI3474_INT_MASK                                            \
	(INT_SUPPLY_EVENT | INT_START_EVENT | INT_P_I_FAULT |      \
	 INT_CLASS_DONE | INT_DISCONNECT | INT_POWER_GOOD_CHANGE | \
	 INT_POWER_ENABLE_CHANGE)

/* SUPPLY_EVENT bits that power off all ports of the quad */
#define SUPPLY_OVER_TEMP BIT(7)
#define SUPPLY_VDD_UVLO_FAIL BIT(6)
#define SUPPLY_VDD_UVLO_WARN BIT(5)
#define SUPPLY_VPWR_UVLO BIT(4)
#define SUPPLY_SHUTDOWN                                         \
	(SUPPLY_OVER_TEMP | SUPPLY_VDD_UVLO_FAIL |              \
	 SUPPLY_VDD_UVLO_WARN | SUPPLY_VPWR_UVLO)

/* Main status registers */
#define POWER_STATUS_REG 0x10
#define PORT_MODE_REG 0x12
#define DETECT_CLASS_ENABLE_REG 0x14
#define PB_POWER_ENABLE_REG 0x19

/* PORTn Current */
#define PORT1_CURRENT_LSB_REG 0x30

/* PORTn Current [mA], return in [nA] */
/* 1000 * ((PORTn_CURRENT_MSB << 8) + PORTn_CURRENT_LSB) / 16384 */
#define SI3474_NA_STEP (1000 * 1000 * 1000 / 16384)

/* VPWR Voltage */
#define VPWR_LSB_REG 0x2E
#define VPWR_MSB_REG 0x2F

/* PORTn Voltage */
#define PORT1_VOLTAGE_LSB_REG 0x32

/* VPWR Voltage [V], return in [uV] */
/* 60 * (( VPWR_MSB << 8) + VPWR_LSB) / 16384 */
#define SI3474_UV_STEP (1000 * 1000 * 60 / 16384)

/* Helper macros */
#define CHAN_IDX(chan) ((chan) % 4)
#define CHAN_BIT(chan) BIT(CHAN_IDX(chan))
#define CHAN_UPPER_BIT(chan) BIT(CHAN_IDX(chan) + 4)

#define CHAN_MASK(chan) (0x03U << (2 * CHAN_IDX(chan)))
#define CHAN_SEMI_AUTO(chan) (0x02U << (2 * CHAN_IDX(chan)))
#define CHAN_REG(base, chan) ((base) + (CHAN_IDX(chan) * 4))

/* PORT12 / PORT34 PCUT_FAULT_4P bits of SUPPLY_EVENT */
#define CHAN_PCUT_FAULT_4P_BIT(chan) BIT(2 + CHAN_IDX(chan) / 2)

/* PORT12 / PORT34 2P4P_MODE bits of POWER_ALLOCATION */
#define CHAN_2P4P_MODE_BIT(chan) BIT(3 + 4 * (CHAN_IDX(chan) / 2))

struct si3474_pi_desc {
	u8 chan[2];
	bool is_4p;
};

/* Per-quad snapshot of the event registers, read clear-on-read */
struct si3474_events {
	u8 power;
	u8 class_detect;
	u8 pcut;
	u8 ilim_start;
	u8 supply;
	u8 power_on_fault;
};

struct si3474_priv {
	struct i2c_client *client[2];
	struct pse_controller_dev pcdev;
	struct device_node *np;
	struct si3474_pi_desc pi[SI3474_MAX_CHANS];
	unsigned long fault_pis;
	unsigned long hosted_pis;
	unsigned long class_pis;
	unsigned long power_pis;
	unsigned long pending_pis;
	bool hw_reset;
};

static struct si3474_priv *to_si3474_priv(struct pse_controller_dev *pcdev)
{
	return container_of(pcdev, struct si3474_priv, pcdev);
}

static void si3474_get_channels(struct si3474_priv *priv, int id,
				u8 *chan0, u8 *chan1)
{
	*chan0 = priv->pi[id].chan[0];
	*chan1 = priv->pi[id].chan[1];
}

static unsigned int si3474_chan_quad(u8 chan)
{
	return chan < 4 ? 0 : 1;
}

static struct i2c_client *si3474_get_chan_client(struct si3474_priv *priv,
						 u8 chan)
{
	return priv->client[si3474_chan_quad(chan)];
}

static int si3474_reg_update(struct i2c_client *client, u8 reg, u8 mask,
			     u8 val)
{
	s32 ret;

	ret = i2c_smbus_read_byte_data(client, reg);
	if (ret < 0)
		return ret;

	if ((ret & mask) == val)
		return 0;

	return i2c_smbus_write_byte_data(client, reg, (ret & ~mask) | val);
}

static bool si3474_chans_auto(u8 port_mode, u8 chan0, u8 chan1)
{
	return (port_mode & CHAN_MASK(chan0)) == CHAN_MASK(chan0) ||
	       (port_mode & CHAN_MASK(chan1)) == CHAN_MASK(chan1);
}

static int si3474_pi_enabled(struct si3474_priv *priv, u8 chan0, u8 chan1)
{
	struct i2c_client *client = si3474_get_chan_client(priv, chan0);
	s32 ret;

	ret = i2c_smbus_read_byte_data(client, PORT_MODE_REG);
	if (ret < 0)
		return ret;

	/* A port in AUTO powers any PD by itself */
	if (si3474_chans_auto(ret, chan0, chan1))
		return 1;

	ret = i2c_smbus_read_byte_data(client, POWER_STATUS_REG);
	if (ret < 0)
		return ret;

	return !!(ret & (CHAN_BIT(chan0) | CHAN_BIT(chan1)));
}

static int si3474_pi_semi_auto(struct si3474_priv *priv, u8 chan0, u8 chan1)
{
	struct i2c_client *client = si3474_get_chan_client(priv, chan0);
	u8 mask, val;
	int ret;

	mask = CHAN_MASK(chan0) | CHAN_MASK(chan1);
	val = CHAN_SEMI_AUTO(chan0) | CHAN_SEMI_AUTO(chan1);
	ret = si3474_reg_update(client, PORT_MODE_REG, mask, val);
	if (ret)
		return ret;

	mask = CHAN_BIT(chan0) | CHAN_UPPER_BIT(chan0) |
	       CHAN_BIT(chan1) | CHAN_UPPER_BIT(chan1);
	return si3474_reg_update(client, DETECT_CLASS_ENABLE_REG, mask, mask);
}

static int si3474_pi_get_admin_state(struct pse_controller_dev *pcdev, int id,
				     struct pse_admin_state *admin_state)
{
	struct si3474_priv *priv = to_si3474_priv(pcdev);
	bool is_enabled;
	u8 chan0, chan1;
	s32 ret;

	si3474_get_channels(priv, id, &chan0, &chan1);

	ret = si3474_pi_enabled(priv, chan0, chan1);
	if (ret < 0) {
		admin_state->c33_admin_state =
			ETHTOOL_C33_PSE_ADMIN_STATE_UNKNOWN;
		return ret;
	}

	is_enabled = ret;

	if (is_enabled)
		admin_state->c33_admin_state =
			ETHTOOL_C33_PSE_ADMIN_STATE_ENABLED;
	else
		admin_state->c33_admin_state =
			ETHTOOL_C33_PSE_ADMIN_STATE_DISABLED;

	return 0;
}

static int si3474_pi_get_pw_status(struct pse_controller_dev *pcdev, int id,
				   struct pse_pw_status *pw_status)
{
	struct si3474_priv *priv = to_si3474_priv(pcdev);
	struct i2c_client *client;
	bool delivering;
	u8 chan0, chan1;
	s32 ret;

	si3474_get_channels(priv, id, &chan0, &chan1);
	client = si3474_get_chan_client(priv, chan0);

	ret = i2c_smbus_read_byte_data(client, POWER_STATUS_REG);
	if (ret < 0) {
		pw_status->c33_pw_status = ETHTOOL_C33_PSE_PW_D_STATUS_UNKNOWN;
		return ret;
	}

	delivering = ret & (CHAN_UPPER_BIT(chan0) | CHAN_UPPER_BIT(chan1));

	if (delivering) {
		clear_bit(id, &priv->fault_pis);
		pw_status->c33_pw_status =
			ETHTOOL_C33_PSE_PW_D_STATUS_DELIVERING;
	} else if (test_bit(id, &priv->fault_pis)) {
		pw_status->c33_pw_status = ETHTOOL_C33_PSE_PW_D_STATUS_FAULT;
	} else {
		pw_status->c33_pw_status = ETHTOOL_C33_PSE_PW_D_STATUS_DISABLED;
	}

	return 0;
}

static int si3474_get_of_channels(struct si3474_priv *priv)
{
	struct pse_pi *pi;
	u32 chan_id;
	u8 pi_no;
	s32 ret;

	for (pi_no = 0; pi_no < SI3474_MAX_CHANS; pi_no++) {
		pi = &priv->pcdev.pi[pi_no];
		bool pairset_found = false;
		u8 pairset_no;

		for (pairset_no = 0; pairset_no < 2; pairset_no++) {
			if (!pi->pairset[pairset_no].np)
				continue;

			pairset_found = true;

			ret = of_property_read_u32(pi->pairset[pairset_no].np,
						   "reg", &chan_id);
			if (ret) {
				dev_err(&priv->client[0]->dev,
					"Failed to read channel reg property\n");
				return ret;
			}
			if (chan_id >= SI3474_MAX_CHANS) {
				dev_err(&priv->client[0]->dev,
					"Incorrect channel number: %u\n", chan_id);
				return -EINVAL;
			}

			priv->pi[pi_no].chan[pairset_no] = chan_id;
			/* Mark as 4-pair if second pairset is present */
			priv->pi[pi_no].is_4p = (pairset_no == 1);
		}

		if (pairset_found && !priv->pi[pi_no].is_4p) {
			dev_err(&priv->client[0]->dev,
				"Second pairset is missing for PI %pOF, only 4p configs are supported\n",
				pi->np);
			return -EINVAL;
		}

		/* The 2P/4P mode bit pairs channels 0+1 and 2+3 of a quad */
		if (pairset_found &&
		    (priv->pi[pi_no].chan[0] ^ 1) != priv->pi[pi_no].chan[1]) {
			dev_err(&priv->client[0]->dev,
				"PI %pOF: channels %u and %u are not a channel pair\n",
				pi->np, priv->pi[pi_no].chan[0],
				priv->pi[pi_no].chan[1]);
			return -EINVAL;
		}
	}

	return 0;
}

static int si3474_ports_init(struct si3474_priv *priv)
{
	u8 mode[2] = {};
	int quad, id;
	u8 chan;
	s32 ret;

	for (id = 0; id < SI3474_MAX_CHANS; id++) {
		if (!priv->pi[id].is_4p)
			continue;

		chan = priv->pi[id].chan[0];
		mode[si3474_chan_quad(chan)] |= CHAN_2P4P_MODE_BIT(chan);
	}

	for (quad = 0; quad < 2; quad++) {
		ret = i2c_smbus_write_byte_data(priv->client[quad],
						PORT_REMAP_REG,
						PORT_REMAP_IDENTITY);
		if (ret)
			return ret;

		ret = i2c_smbus_read_byte_data(priv->client[quad],
					       POWER_ALLOCATION_REG);
		if (ret < 0)
			return ret;

		ret = (ret & ~POWER_ALLOCATION_4P_MASK) | mode[quad];
		ret = i2c_smbus_write_byte_data(priv->client[quad],
						POWER_ALLOCATION_REG, ret);
		if (ret)
			return ret;
	}

	return 0;
}

static int si3474_setup_pi_matrix(struct pse_controller_dev *pcdev)
{
	struct si3474_priv *priv = to_si3474_priv(pcdev);
	s32 ret;

	ret = si3474_get_of_channels(priv);
	if (ret < 0) {
		dev_warn(&priv->client[0]->dev,
			 "Unable to parse DT PSE power interface matrix\n");
		return ret;
	}

	if (!priv->hw_reset)
		return 0;

	return si3474_ports_init(priv);
}

static int si3474_pi_power_on(struct si3474_priv *priv, int id)
{
	struct i2c_client *client;
	u8 chan0, chan1;
	int ret;

	si3474_get_channels(priv, id, &chan0, &chan1);
	client = si3474_get_chan_client(priv, chan0);

	ret = si3474_pi_enabled(priv, chan0, chan1);
	if (ret < 0)
		return ret;

	set_bit(id, &priv->power_pis);
	clear_bit(id, &priv->fault_pis);

	/* A second PB_POWER_ON during the power-up sequence trips ILIM */
	if (ret || test_bit(id, &priv->pending_pis))
		return 0;

	ret = si3474_pi_semi_auto(priv, chan0, chan1);
	if (ret)
		return ret;

	ret = i2c_smbus_write_byte_data(client, PB_POWER_ENABLE_REG,
					CHAN_BIT(chan0) | CHAN_BIT(chan1));
	if (ret)
		return ret;

	set_bit(id, &priv->pending_pis);

	return 0;
}

static int si3474_pi_power_off(struct si3474_priv *priv, int id)
{
	struct i2c_client *client;
	u8 chan0, chan1;
	int ret;

	si3474_get_channels(priv, id, &chan0, &chan1);
	client = si3474_get_chan_client(priv, chan0);

	ret = si3474_pi_semi_auto(priv, chan0, chan1);
	if (ret)
		return ret;

	ret = i2c_smbus_write_byte_data(client, PB_POWER_ENABLE_REG,
					CHAN_UPPER_BIT(chan0) |
					CHAN_UPPER_BIT(chan1));
	if (ret)
		return ret;

	clear_bit(id, &priv->power_pis);
	clear_bit(id, &priv->pending_pis);
	clear_bit(id, &priv->fault_pis);
	clear_bit(id, &priv->class_pis);

	/* PB_POWER_OFF also clears DETECT_CLASS_ENABLE */
	return si3474_pi_semi_auto(priv, chan0, chan1);
}

static int si3474_pi_enable(struct pse_controller_dev *pcdev, int id)
{
	struct si3474_priv *priv = to_si3474_priv(pcdev);
	struct i2c_client *client;
	u8 chan0, chan1;
	s32 ret;
	u8 val;

	if (test_bit(id, &priv->hosted_pis))
		return si3474_pi_power_on(priv, id);

	si3474_get_channels(priv, id, &chan0, &chan1);
	client = si3474_get_chan_client(priv, chan0);

	/* Release PI from shutdown */
	ret = i2c_smbus_read_byte_data(client, PORT_MODE_REG);
	if (ret < 0)
		return ret;

	val = (u8)ret;
	val |= CHAN_MASK(chan0);
	val |= CHAN_MASK(chan1);

	ret = i2c_smbus_write_byte_data(client, PORT_MODE_REG, val);
	if (ret)
		return ret;

	clear_bit(id, &priv->fault_pis);

	/* DETECT_CLASS_ENABLE must be set when using AUTO mode,
	 * otherwise PI does not power up - datasheet section 2.10.2
	 */
	ret = i2c_smbus_read_byte_data(client, DETECT_CLASS_ENABLE_REG);
	if (ret < 0)
		return ret;

	val = (u8)ret;
	val |= CHAN_BIT(chan0) | CHAN_UPPER_BIT(chan0) |
	       CHAN_BIT(chan1) | CHAN_UPPER_BIT(chan1);

	ret = i2c_smbus_write_byte_data(client, DETECT_CLASS_ENABLE_REG, val);
	if (ret)
		return ret;

	return 0;
}

static int si3474_pi_disable(struct pse_controller_dev *pcdev, int id)
{
	struct si3474_priv *priv = to_si3474_priv(pcdev);
	struct i2c_client *client;
	u8 chan0, chan1;
	s32 ret;
	u8 val;

	if (test_bit(id, &priv->hosted_pis))
		return si3474_pi_power_off(priv, id);

	si3474_get_channels(priv, id, &chan0, &chan1);
	client = si3474_get_chan_client(priv, chan0);

	/* Set PI in shutdown mode */
	ret = i2c_smbus_read_byte_data(client, PORT_MODE_REG);
	if (ret < 0)
		return ret;

	val = (u8)ret;
	val &= ~CHAN_MASK(chan0);
	val &= ~CHAN_MASK(chan1);

	ret = i2c_smbus_write_byte_data(client, PORT_MODE_REG, val);
	if (ret)
		return ret;

	clear_bit(id, &priv->fault_pis);

	return 0;
}

static int si3474_pi_get_chan_current(struct si3474_priv *priv, u8 chan)
{
	struct i2c_client *client;
	u64 tmp_64;
	s32 ret;
	u8 reg;

	client = si3474_get_chan_client(priv, chan);

	/* Registers 0x30 to 0x3d */
	reg = CHAN_REG(PORT1_CURRENT_LSB_REG, chan);

	ret = i2c_smbus_read_word_data(client, reg);
	if (ret < 0)
		return ret;

	tmp_64 = ret * SI3474_NA_STEP;

	/* uA = nA / 1000 */
	tmp_64 = DIV_ROUND_CLOSEST_ULL(tmp_64, 1000);
	return (int)tmp_64;
}

static int si3474_pi_get_chan_voltage(struct si3474_priv *priv, u8 chan)
{
	struct i2c_client *client;
	s32 ret;
	u32 val;
	u8 reg;

	client = si3474_get_chan_client(priv, chan);

	/* Registers 0x32 to 0x3f */
	reg = CHAN_REG(PORT1_VOLTAGE_LSB_REG, chan);

	ret = i2c_smbus_read_word_data(client, reg);
	if (ret < 0)
		return ret;

	val = ret * SI3474_UV_STEP;

	return (int)val;
}

static int si3474_pi_get_voltage(struct pse_controller_dev *pcdev, int id)
{
	struct si3474_priv *priv = to_si3474_priv(pcdev);
	struct i2c_client *client;
	u8 chan0, chan1;
	s32 ret;

	si3474_get_channels(priv, id, &chan0, &chan1);
	client = si3474_get_chan_client(priv, chan0);

	/* Check which channels are enabled*/
	ret = i2c_smbus_read_byte_data(client, POWER_STATUS_REG);
	if (ret < 0)
		return ret;

	/* Take voltage from the first enabled channel */
	if (ret & CHAN_BIT(chan0))
		ret = si3474_pi_get_chan_voltage(priv, chan0);
	else if (ret & CHAN_BIT(chan1))
		ret = si3474_pi_get_chan_voltage(priv, chan1);
	else
		/* 'should' be no voltage in this case */
		return 0;

	return ret;
}

static int si3474_pi_get_actual_pw(struct pse_controller_dev *pcdev, int id)
{
	struct si3474_priv *priv = to_si3474_priv(pcdev);
	u8 chan0, chan1;
	u32 uV, uA;
	u64 tmp_64;
	s32 ret;

	ret = si3474_pi_get_voltage(&priv->pcdev, id);

	/* Do not read currents if voltage is 0 */
	if (ret <= 0)
		return ret;
	uV = ret;

	si3474_get_channels(priv, id, &chan0, &chan1);

	ret = si3474_pi_get_chan_current(priv, chan0);
	if (ret < 0)
		return ret;
	uA = ret;

	ret = si3474_pi_get_chan_current(priv, chan1);
	if (ret < 0)
		return ret;
	uA += ret;

	tmp_64 = uV;
	tmp_64 *= uA;
	/* mW = uV * uA / 1000000000 */
	return DIV_ROUND_CLOSEST_ULL(tmp_64, 1000000000);
}

static int si3474_events_read(struct i2c_client *client,
			      struct si3474_events *ev)
{
	s32 ret;

	ret = i2c_smbus_read_byte_data(client, INTERRUPT_REG);
	if (ret < 0)
		return ret;

	if (!(ret & SI3474_INT_MASK))
		return 0;

	ret = i2c_smbus_read_byte_data(client, POWER_EVENT_COR_REG);
	if (ret < 0)
		return ret;
	ev->power = ret;

	ret = i2c_smbus_read_byte_data(client, CLASS_DETECT_EVENT_COR_REG);
	if (ret < 0)
		return ret;
	ev->class_detect = ret;

	ret = i2c_smbus_read_byte_data(client, DISCONNECT_PCUT_FAULT_COR_REG);
	if (ret < 0)
		return ret;
	ev->pcut = ret;

	ret = i2c_smbus_read_byte_data(client, ILIM_START_FAULT_COR_REG);
	if (ret < 0)
		return ret;
	ev->ilim_start = ret;

	ret = i2c_smbus_read_byte_data(client, SUPPLY_EVENT_COR_REG);
	if (ret < 0)
		return ret;
	ev->supply = ret;

	/* START_EVENT stays set until POWER_ON_FAULT is read as well */
	ret = i2c_smbus_read_byte_data(client, POWER_ON_FAULT_COR_REG);
	if (ret < 0)
		return ret;
	ev->power_on_fault = ret;

	return 0;
}

static bool si3474_chan_over_current(const struct si3474_events *ev, u8 chan)
{
	return (ev->pcut & CHAN_BIT(chan)) ||
	       (ev->ilim_start & (CHAN_BIT(chan) | CHAN_UPPER_BIT(chan))) ||
	       (ev->supply & CHAN_PCUT_FAULT_4P_BIT(chan));
}

static int si3474_pgood(struct si3474_priv *priv, u8 chan,
			u8 upper_chan_bits)
{
	struct i2c_client *client = si3474_get_chan_client(priv, chan);
	s32 ret;

	ret = i2c_smbus_read_byte_data(client, POWER_STATUS_REG);
	if (ret < 0)
		return ret;

	return !!(ret & upper_chan_bits);
}

static int si3474_chan_pgood(struct si3474_priv *priv, u8 chan)
{
	return si3474_pgood(priv, chan, CHAN_UPPER_BIT(chan));
}

/* The two channels of a 4-pair PI form a channel pair, so they share a quad
 * and a single POWER_STATUS register.  The PD is considered present if either
 * channel is power good.
 */
static int si3474_pi_pgood(struct si3474_priv *priv, u8 chan0, u8 chan1)
{
	return si3474_pgood(priv, chan0, CHAN_UPPER_BIT(chan0) |
			   CHAN_UPPER_BIT(chan1));
}

static void si3474_pi_fet_change(struct si3474_priv *priv, int id,
				 u8 chan0, u8 chan1)
{
	clear_bit(id, &priv->pending_pis);

	if (!test_bit(id, &priv->hosted_pis) ||
	    test_bit(id, &priv->power_pis))
		return;

	/* PB_POWER_OFF does not cancel a PB_POWER_ON still in progress */
	if (si3474_pi_enabled(priv, chan0, chan1) > 0)
		si3474_pi_power_off(priv, id);
}

static void si3474_pi_map_event(struct si3474_priv *priv, int id,
				const struct si3474_events *ev,
				unsigned long *notifs,
				unsigned long *notifs_mask)
{
	bool over_current = false, power_change = false;
	bool classification = false, disconnection = false;
	bool power_on_fault = false, fet_change = false;
	bool over_temp = false, supply_off = false;
	const struct si3474_events *quad_ev;
	u8 chan[2];
	int i;

	if (!priv->pi[id].is_4p)
		return;

	si3474_get_channels(priv, id, &chan[0], &chan[1]);

	for (i = 0; i < 2; i++) {
		bool chan_class, chan_dis;

		quad_ev = &ev[si3474_chan_quad(chan[i])];
		over_current |= si3474_chan_over_current(quad_ev, chan[i]);
		power_change |= quad_ev->power &
				(CHAN_BIT(chan[i]) | CHAN_UPPER_BIT(chan[i]));
		fet_change |= quad_ev->power & CHAN_BIT(chan[i]);
		power_on_fault |= quad_ev->power_on_fault & CHAN_MASK(chan[i]);
		over_temp |= quad_ev->supply & SUPPLY_OVER_TEMP;
		supply_off |= quad_ev->supply & SUPPLY_SHUTDOWN;
		chan_class = quad_ev->class_detect & CHAN_UPPER_BIT(chan[i]);
		chan_dis = quad_ev->pcut & CHAN_UPPER_BIT(chan[i]);

		/* CLASS_DONE and DISCONNECTION latch independently, so both
		 * can be set if the PD was unplugged and replugged before the
		 * events were read.  The power good state resolves the
		 * conflict, which the core rejects for a single PI.  Keep the
		 * classification on a status read error, as a stuck-off port
		 * is worse than a ghost delivery.
		 */
		if (chan_class && chan_dis) {
			if (!si3474_chan_pgood(priv, chan[i]))
				chan_class = false;
			else
				chan_dis = false;
		}
		classification |= chan_class;
		disconnection |= chan_dis;
	}

	/* The per-channel resolution above assumes the two channels of a
	 * 4-pair PI reflect the same PD.  If they disagreed, the PI can still
	 * carry both CLASSIFICATION and DISCONNECTION, which the core rejects
	 * for a single PI.  Fall back to the PI power good state, keeping the
	 * classification on a status read error.
	 */
	if (classification && disconnection) {
		if (!si3474_pi_pgood(priv, chan[0], chan[1]))
			classification = false;
		else
			disconnection = false;
	}

	/* A refused PB_POWER_ON only shows in POWER_ON_FAULT, without INTb */
	if (over_current || disconnection || power_on_fault || supply_off) {
		clear_bit(id, &priv->class_pis);
		clear_bit(id, &priv->pending_pis);
	}

	if (fet_change)
		si3474_pi_fet_change(priv, id, chan[0], chan[1]);

	/* SEMI_AUTO repeats the class probe for as long as the PI is off */
	if (classification && test_and_set_bit(id, &priv->class_pis))
		classification = false;

	if (over_current) {
		set_bit(id, &priv->fault_pis);
		notifs[id] |= ETHTOOL_PSE_EVENT_OVER_CURRENT;
	}

	if (over_temp)
		notifs[id] |= ETHTOOL_PSE_EVENT_OVER_TEMP;
	if (classification)
		notifs[id] |= ETHTOOL_C33_PSE_EVENT_CLASSIFICATION;
	if (disconnection)
		notifs[id] |= ETHTOOL_C33_PSE_EVENT_DISCONNECTION;

	if (over_current || over_temp || classification || disconnection ||
	    power_change)
		set_bit(id, notifs_mask);
}

static int si3474_map_event(int irq, struct pse_controller_dev *pcdev,
			    unsigned long *notifs, unsigned long *notifs_mask)
{
	struct si3474_priv *priv = to_si3474_priv(pcdev);
	struct si3474_events ev[2] = {};
	int quad, id, ret = 0, err;

	/* Events of a quad that was read are consumed even if the other fails */
	for (quad = 0; quad < 2; quad++) {
		err = si3474_events_read(priv->client[quad], &ev[quad]);
		if (err)
			ret = err;
	}

	for (id = 0; id < SI3474_MAX_CHANS; id++)
		si3474_pi_map_event(priv, id, ev, notifs, notifs_mask);

	return bitmap_empty(notifs_mask, pcdev->nr_lines) ? ret : 0;
}

static int si3474_pi_hosted_init(struct si3474_priv *priv, int id)
{
	struct i2c_client *client;
	u8 chan0, chan1;
	s32 ret;

	si3474_get_channels(priv, id, &chan0, &chan1);
	client = si3474_get_chan_client(priv, chan0);

	ret = i2c_smbus_read_byte_data(client, PORT_MODE_REG);
	if (ret < 0)
		return ret;

	if (si3474_chans_auto(ret, chan0, chan1)) {
		set_bit(id, &priv->power_pis);
		return 0;
	}

	ret = si3474_pi_enabled(priv, chan0, chan1);
	if (ret < 0)
		return ret;

	if (ret)
		set_bit(id, &priv->power_pis);

	return si3474_pi_semi_auto(priv, chan0, chan1);
}

static int si3474_setup_irq(struct si3474_priv *priv, int irq)
{
	struct pse_irq_desc irq_desc = {
		.name = "si3474-irq",
		.map_event = si3474_map_event,
	};
	int quad, id, ret;

	/* The core only controls the power of a PI in a power domain */
	for (id = 0; id < SI3474_MAX_CHANS; id++) {
		if (!priv->pi[id].is_4p || !priv->pcdev.pi[id].pw_d)
			continue;

		ret = si3474_pi_hosted_init(priv, id);
		if (ret)
			return ret;

		set_bit(id, &priv->hosted_pis);
	}

	/* Latched events stay pending to sync the PIs already powered */
	for (quad = 0; quad < 2; quad++) {
		ret = i2c_smbus_write_byte_data(priv->client[quad],
						INTERRUPT_MASK_REG,
						SI3474_INT_MASK);
		if (ret)
			return ret;
	}

	return devm_pse_irq_helper(&priv->pcdev, irq, 0, &irq_desc);
}

static const struct pse_controller_ops si3474_ops = {
	.setup_pi_matrix = si3474_setup_pi_matrix,
	.pi_enable = si3474_pi_enable,
	.pi_disable = si3474_pi_disable,
	.pi_get_actual_pw = si3474_pi_get_actual_pw,
	.pi_get_voltage = si3474_pi_get_voltage,
	.pi_get_admin_state = si3474_pi_get_admin_state,
	.pi_get_pw_status = si3474_pi_get_pw_status,
};

static int si3474_hw_reset(struct si3474_priv *priv, struct device *dev)
{
	struct gpio_desc *reset;

	reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(reset))
		return dev_err_probe(dev, PTR_ERR(reset),
				     "Failed to get reset GPIO\n");

	if (!reset)
		return 0;

	usleep_range(SI3474_RESET_PULSE_US, 2 * SI3474_RESET_PULSE_US);
	gpiod_set_value_cansleep(reset, 0);
	fsleep(SI3474_BOOT_US);
	priv->hw_reset = true;

	return 0;
}

static void si3474_ancillary_i2c_remove(void *data)
{
	struct i2c_client *client = data;

	i2c_unregister_device(client);
}

static int si3474_i2c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct si3474_priv *priv;
	u8 fw_version;
	s32 ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C)) {
		dev_err(dev, "i2c check functionality failed\n");
		return -ENXIO;
	}

	priv = devm_kzalloc_obj(dev, *priv);
	if (!priv)
		return -ENOMEM;

	ret = si3474_hw_reset(priv, dev);
	if (ret)
		return ret;

	ret = i2c_smbus_read_byte_data(client, VENDOR_IC_ID_REG);
	if (ret < 0)
		return ret;

	if (ret != SI3474_DEVICE_ID) {
		dev_err(dev, "Wrong device ID: 0x%x\n", ret);
		return -ENXIO;
	}

	ret = i2c_smbus_read_byte_data(client, FIRMWARE_REVISION_REG);
	if (ret < 0)
		return ret;
	fw_version = ret;

	ret = i2c_smbus_read_byte_data(client, CHIP_REVISION_REG);
	if (ret < 0)
		return ret;

	dev_dbg(dev, "Chip revision: 0x%x, firmware version: 0x%x\n",
		ret, fw_version);

	priv->client[0] = client;
	i2c_set_clientdata(client, priv);

	priv->client[1] = i2c_new_ancillary_device(priv->client[0], "secondary",
						   priv->client[0]->addr + 1);
	if (IS_ERR(priv->client[1]))
		return PTR_ERR(priv->client[1]);

	ret = devm_add_action_or_reset(dev, si3474_ancillary_i2c_remove, priv->client[1]);
	if (ret)
		return ret;

	ret = i2c_smbus_read_byte_data(priv->client[1], VENDOR_IC_ID_REG);
	if (ret < 0) {
		dev_err(&priv->client[1]->dev, "Cannot access secondary PSE controller\n");
		return ret;
	}

	if (ret != SI3474_DEVICE_ID) {
		dev_err(&priv->client[1]->dev,
			"Wrong device ID for secondary PSE controller: 0x%x\n", ret);
		return -ENXIO;
	}

	priv->np = dev->of_node;
	priv->pcdev.owner = THIS_MODULE;
	priv->pcdev.ops = &si3474_ops;
	priv->pcdev.dev = dev;
	priv->pcdev.types = ETHTOOL_PSE_C33;
	priv->pcdev.nr_lines = SI3474_MAX_CHANS;

	ret = devm_pse_controller_register(dev, &priv->pcdev);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to register PSE controller\n");

	if (client->irq <= 0)
		return 0;

	return si3474_setup_irq(priv, client->irq);
}

static const struct i2c_device_id si3474_id[] = {
	{ .name = "si3474" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, si3474_id);

static const struct of_device_id si3474_of_match[] = {
	{
		.compatible = "skyworks,si3474",
	},
	{},
};
MODULE_DEVICE_TABLE(of, si3474_of_match);

static struct i2c_driver si3474_driver = {
	.probe = si3474_i2c_probe,
	.id_table = si3474_id,
	.driver = {
		.name = "si3474",
		.of_match_table = si3474_of_match,
	},
};
module_i2c_driver(si3474_driver);

MODULE_AUTHOR("Piotr Kubik <piotr.kubik@adtran.com>");
MODULE_DESCRIPTION("Skyworks Si3474 PoE PSE Controller driver");
MODULE_LICENSE("GPL");
