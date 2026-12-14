// SPDX-License-Identifier: GPL-2.0-only
/*
 * Bitland embedded controller driver for the Lenovo ThinkBook 16p Gen 2
 *
 * The embedded controller (ITE, Bitland firmware) keeps its fan and charge
 * control state in internal RAM outside the ACPI EC address space, reached
 * through two vendor EC commands (see <linux/platform_data/x86/bitland-ec.h>).
 * This driver sets the battery charge thresholds and creates an auxiliary
 * device for the fans, handled by the bitland-ec-hwmon driver.
 *
 * Battery charge thresholds go through a command mailbox polled by the EC
 * main loop: group 0x8150, sub-command 0x8151, status 0x8152 (0x55 = done),
 * arguments 0x8153-0x8154. Group 0x10 sub-command 0x0D stores stop/start
 * percentages at 0x83A9/0x83AB and sets the "limit active" (0x83C0 bit 3)
 * and "user limit" (bit 6) flags; sub-command 0x0F clears the flags. While
 * the user limit flag is set, the fixed 60/55 Lenovo conservation mode does
 * not override it. No ACPI table accesses the mailbox: AML reaches EC RAM
 * only through the 0xFE00D400 and 0xFE00DA00 memory windows (EC RAM 0x8400
 * and 0x8A00 onwards). The fan driver does not use the mailbox.
 *
 * The addresses were found by static analysis of the EC firmware contained
 * in Lenovo's BIOS update GXCN50WW, the last release for this machine, and
 * verified on hardware. The driver only binds to that BIOS version.
 */

#include <acpi/battery.h>
#include <linux/acpi.h>
#include <linux/array_size.h>
#include <linux/auxiliary_bus.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/dmi.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/iopoll.h>
#include <linux/lockdep.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_data/x86/bitland-ec.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/types.h>

#define BITLAND_EC_PWM_CYCLE		0x1841
#define BITLAND_EC_FAN1_RPM_HI		0x8830
#define BITLAND_EC_FAN2_RPM_HI		0x8832
#define BITLAND_EC_RPM_HI_MAX		0x0F	/* the firmware clamps at 4000 RPM */

#define BITLAND_EC_MB_GROUP		0x8150
#define BITLAND_EC_MB_SUB		0x8151
#define BITLAND_EC_MB_STATUS		0x8152
#define BITLAND_EC_MB_ARG0		0x8153
#define BITLAND_EC_MB_ARG1		0x8154
#define BITLAND_EC_MB_GROUP_BATTERY	0x10
#define BITLAND_EC_MB_SUB_SET_LIMIT	0x0D
#define BITLAND_EC_MB_SUB_CLEAR_LIMIT	0x0F
#define BITLAND_EC_MB_STATUS_OK		0x55
#define BITLAND_EC_MB_POLL_US		20000
#define BITLAND_EC_MB_TIMEOUT_US	2000000

#define BITLAND_EC_LIMIT_FLAGS		0x83C0
#define BITLAND_EC_LIMIT_ACTIVE		BIT(3)
#define BITLAND_EC_LIMIT_USER		BIT(6)
#define BITLAND_EC_LIMIT_STOP		0x83A9
#define BITLAND_EC_LIMIT_START		0x83AB

#define BITLAND_EC_CHARGE_END_MIN	50
#define BITLAND_EC_CHARGE_START_MIN	40
#define BITLAND_EC_CHARGE_HYSTERESIS	5	/* as in the firmware's own presets */

struct bitland_ec {
	struct device *dev;
	struct mutex mb_lock;	/* serializes the EC command mailbox */
	struct acpi_battery_hook hook;
};

/* Run one EC mailbox command. Caller holds mb_lock. */
static int bitland_ec_mb_command(struct bitland_ec *ec, u8 sub, u8 arg0, u8 arg1)
{
	int ret, err;
	u8 val;

	lockdep_assert_held(&ec->mb_lock);

	ret = bitland_ec_read(BITLAND_EC_MB_GROUP, &val);
	if (ret)
		return ret;
	if (val)
		return -EBUSY;

	/* The EC sets the status on completion; clear any earlier result. */
	ret = bitland_ec_write(BITLAND_EC_MB_STATUS, 0);
	if (ret)
		return ret;
	ret = bitland_ec_write(BITLAND_EC_MB_SUB, sub);
	if (ret)
		return ret;
	ret = bitland_ec_write(BITLAND_EC_MB_ARG0, arg0);
	if (ret)
		return ret;
	ret = bitland_ec_write(BITLAND_EC_MB_ARG1, arg1);
	if (ret)
		return ret;
	/* Written last: the EC acts on a non-zero group. */
	ret = bitland_ec_write(BITLAND_EC_MB_GROUP, BITLAND_EC_MB_GROUP_BATTERY);
	if (ret)
		return ret;

	err = read_poll_timeout(bitland_ec_read, ret, ret || !val,
				BITLAND_EC_MB_POLL_US, BITLAND_EC_MB_TIMEOUT_US,
				true, BITLAND_EC_MB_GROUP, &val);
	if (ret)
		return ret;
	if (err) {
		dev_warn(ec->dev, "EC mailbox command %#x timed out\n", sub);
		return err;
	}

	ret = bitland_ec_read(BITLAND_EC_MB_STATUS, &val);
	if (ret)
		return ret;

	return val == BITLAND_EC_MB_STATUS_OK ? 0 : -EIO;
}

/* Without an active limit the battery charges to 100%, reported as 0/100. */
static int bitland_ec_get_charge_limit(u8 *flags, int *start, int *end)
{
	u8 stop, resume;
	int ret;

	ret = bitland_ec_read(BITLAND_EC_LIMIT_FLAGS, flags);
	if (ret)
		return ret;
	if (!(*flags & BITLAND_EC_LIMIT_ACTIVE)) {
		*start = 0;
		*end = 100;
		return 0;
	}

	ret = bitland_ec_read(BITLAND_EC_LIMIT_START, &resume);
	if (ret)
		return ret;
	ret = bitland_ec_read(BITLAND_EC_LIMIT_STOP, &stop);
	if (ret)
		return ret;

	*start = resume;
	*end = stop;
	return 0;
}

/* Caller holds mb_lock and passes a validated pair. */
static int bitland_ec_set_charge_limit(struct bitland_ec *ec, int start, int end)
{
	const u8 want = BITLAND_EC_LIMIT_ACTIVE | BITLAND_EC_LIMIT_USER;
	u8 flags, stop, resume;
	int ret;

	ret = bitland_ec_mb_command(ec, BITLAND_EC_MB_SUB_SET_LIMIT, end, start);
	if (ret)
		return ret;

	/* Confirm the EC stored the pair and enabled the limit. */
	ret = bitland_ec_read(BITLAND_EC_LIMIT_FLAGS, &flags);
	if (ret)
		return ret;
	ret = bitland_ec_read(BITLAND_EC_LIMIT_STOP, &stop);
	if (ret)
		return ret;
	ret = bitland_ec_read(BITLAND_EC_LIMIT_START, &resume);
	if (ret)
		return ret;

	if ((flags & want) != want || stop != end || resume != start)
		return -EIO;

	return 0;
}

/*
 * Caller holds mb_lock. Only a user limit is cleared; conservation mode,
 * when enabled, re-applies its own limit afterwards.
 */
static int bitland_ec_clear_charge_limit(struct bitland_ec *ec, u8 flags)
{
	int ret;

	if (!(flags & BITLAND_EC_LIMIT_USER))
		return 0;

	ret = bitland_ec_mb_command(ec, BITLAND_EC_MB_SUB_CLEAR_LIMIT, 0, 0);
	if (ret)
		return ret;

	ret = bitland_ec_read(BITLAND_EC_LIMIT_FLAGS, &flags);
	if (ret)
		return ret;

	return flags & BITLAND_EC_LIMIT_USER ? -EIO : 0;
}

static const enum power_supply_property bitland_ec_battery_props[] = {
	POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD,
};

static int bitland_ec_battery_get(struct power_supply *psy,
				  const struct power_supply_ext *ext,
				  void *data, enum power_supply_property psp,
				  union power_supply_propval *val)
{
	struct bitland_ec *ec = data;
	int start, end, ret;
	u8 flags;

	guard(mutex)(&ec->mb_lock);

	ret = bitland_ec_get_charge_limit(&flags, &start, &end);
	if (ret)
		return ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
		val->intval = start;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		val->intval = end;
		return 0;
	default:
		return -EINVAL;
	}
}

/*
 * The EC takes both thresholds at once, so the other one is kept. Values are
 * rounded into what the EC supports: end 50-100, start 40 to end - 5. End 100
 * removes the limit; while no limit is active, start alone changes nothing.
 */
static int bitland_ec_battery_set(struct power_supply *psy,
				  const struct power_supply_ext *ext,
				  void *data, enum power_supply_property psp,
				  const union power_supply_propval *val)
{
	struct bitland_ec *ec = data;
	int start, end, ret;
	u8 flags;

	if (val->intval < 0 || val->intval > 100)
		return -EINVAL;

	guard(mutex)(&ec->mb_lock);

	ret = bitland_ec_get_charge_limit(&flags, &start, &end);
	if (ret)
		return ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
		if (end == 100)
			return 0;	/* no active limit: nothing to adjust */
		/* end was read back from the EC: do not build on a bad value. */
		if (end < BITLAND_EC_CHARGE_END_MIN || end > 99)
			return -EIO;
		start = val->intval;
		break;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		if (val->intval == 100)
			return bitland_ec_clear_charge_limit(ec, flags);
		end = max(val->intval, BITLAND_EC_CHARGE_END_MIN);
		if (!start || start > end - BITLAND_EC_CHARGE_HYSTERESIS)
			start = end - BITLAND_EC_CHARGE_HYSTERESIS;
		break;
	default:
		return -EINVAL;
	}

	start = clamp(start, BITLAND_EC_CHARGE_START_MIN,
		      end - BITLAND_EC_CHARGE_HYSTERESIS);

	return bitland_ec_set_charge_limit(ec, start, end);
}

static int bitland_ec_battery_writeable(struct power_supply *psy,
					const struct power_supply_ext *ext,
					void *data, enum power_supply_property psp)
{
	return true;
}

static const struct power_supply_ext bitland_ec_battery_ext = {
	.name = "bitland_ec",
	.properties = bitland_ec_battery_props,
	.num_properties = ARRAY_SIZE(bitland_ec_battery_props),
	.get_property = bitland_ec_battery_get,
	.set_property = bitland_ec_battery_set,
	.property_is_writeable = bitland_ec_battery_writeable,
};

static int bitland_ec_battery_add(struct power_supply *battery,
				  struct acpi_battery_hook *hook)
{
	struct bitland_ec *ec = container_of(hook, struct bitland_ec, hook);

	return power_supply_register_extension(battery, &bitland_ec_battery_ext,
					       ec->dev, ec);
}

static int bitland_ec_battery_remove(struct power_supply *battery,
				     struct acpi_battery_hook *hook)
{
	power_supply_unregister_extension(battery, &bitland_ec_battery_ext);
	return 0;
}

/*
 * Read-only check that the EC answers and its fan state looks as expected.
 * Only the RPM high bytes are checked, so a reading the EC is updating cannot
 * fail it.
 */
static int __init bitland_ec_check(void)
{
	static const u16 rpm_hi[] = { BITLAND_EC_FAN1_RPM_HI, BITLAND_EC_FAN2_RPM_HI };
	unsigned int i;
	u8 val;
	int ret;

	ret = bitland_ec_read(BITLAND_EC_PWM_CYCLE, &val);
	if (ret)
		return ret;
	if (!val)
		return -ENODEV;

	for (i = 0; i < ARRAY_SIZE(rpm_hi); i++) {
		ret = bitland_ec_read(rpm_hi[i], &val);
		if (ret)
			return ret;
		if (val > BITLAND_EC_RPM_HI_MAX)
			return -ENODEV;
	}

	return 0;
}

static int __init bitland_ec_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct auxiliary_device *adev;
	struct bitland_ec *ec;
	int ret;

	ret = bitland_ec_check();
	if (ret)
		return dev_err_probe(dev, ret, "unexpected EC state\n");

	ec = devm_kzalloc_obj(dev, *ec);
	if (!ec)
		return -ENOMEM;

	ec->dev = dev;
	ret = devm_mutex_init(dev, &ec->mb_lock);
	if (ret)
		return ret;

	adev = devm_auxiliary_device_create(dev, BITLAND_EC_AUX_FAN, NULL);
	if (!adev)
		return dev_err_probe(dev, -ENODEV, "failed to create fan device\n");

	ec->hook.name = "bitland_ec";
	ec->hook.add_battery = bitland_ec_battery_add;
	ec->hook.remove_battery = bitland_ec_battery_remove;

	return devm_battery_hook_register(dev, &ec->hook);
}

/*
 * Only the firmware whose EC was analysed; GXCN50WW is the final release.
 * The EC firmware ships inside the BIOS update and SMBIOS reports its
 * release separately.
 */
static const struct dmi_system_id bitland_ec_dmi_table[] __initconst = {
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "LENOVO"),
			DMI_EXACT_MATCH(DMI_PRODUCT_FAMILY, "ThinkBook 16p G2 ACH"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "GXCN50WW"),
			DMI_EXACT_MATCH(DMI_EC_FIRMWARE_RELEASE, "1.50"),
		},
	},
	{ }
};
MODULE_DEVICE_TABLE(dmi, bitland_ec_dmi_table);

static struct platform_driver bitland_ec_driver = {
	.driver = {
		.name = "bitland_ec",
	},
};

static struct platform_device *bitland_ec_pdev;

static int __init bitland_ec_init(void)
{
	if (!dmi_check_system(bitland_ec_dmi_table))
		return -ENODEV;

	bitland_ec_pdev = platform_create_bundle(&bitland_ec_driver, bitland_ec_probe,
						 NULL, 0, NULL, 0);

	return PTR_ERR_OR_ZERO(bitland_ec_pdev);
}
module_init(bitland_ec_init);

static void __exit bitland_ec_exit(void)
{
	platform_device_unregister(bitland_ec_pdev);
	platform_driver_unregister(&bitland_ec_driver);
}
module_exit(bitland_ec_exit);

MODULE_AUTHOR("Luis Felipe Domínguez Vega <ldominguezvega@gmail.com>");
MODULE_DESCRIPTION("Bitland EC driver for the Lenovo ThinkBook 16p Gen 2");
MODULE_LICENSE("GPL");
