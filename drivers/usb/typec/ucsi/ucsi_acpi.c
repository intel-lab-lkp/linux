// SPDX-License-Identifier: GPL-2.0
/*
 * UCSI ACPI driver
 *
 * Copyright (C) 2017, Intel Corporation
 * Author: Heikki Krogerus <heikki.krogerus@linux.intel.com>
 */

#include <linux/platform_device.h>
#include <linux/module.h>
#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/kfifo.h>
#include <linux/spinlock.h>
#include <linux/wait.h>

#include "ucsi.h"

#define UCSI_DSM_UUID		"6f8398c2-7ca4-11e4-ad36-631042b5008f"
#define UCSI_DSM_FUNC_WRITE	1
#define UCSI_DSM_FUNC_READ	2

/* ASUS ExpertBook B3405CCA, see ucsi_expertbook_sync_control() */
struct ucsi_expertbook {
	spinlock_t lock;		/* for waiting and for adding events */
	wait_queue_head_t wait;
	DECLARE_KFIFO(events, u32, 8);	/* the CCI of every notification */
	bool waiting;			/* a command is being handled */
	bool ack_change;		/* the next ACK covers a change, too */
	unsigned long changes;		/* connectors the core has to look at */
};

struct ucsi_acpi {
	struct device *dev;
	struct ucsi *ucsi;
	void *base;
	bool check_bogus_event;
	guid_t guid;
	u64 cmd;
	unsigned long cmd_time;
	struct ucsi_expertbook eb;
};

static int ucsi_acpi_dsm(struct ucsi_acpi *ua, int func)
{
	union acpi_object *obj;

	obj = acpi_evaluate_dsm(ACPI_HANDLE(ua->dev), &ua->guid, 1, func,
				NULL);
	if (!obj) {
		dev_err(ua->dev, "%s: failed to evaluate _DSM %d\n",
			__func__, func);
		return -EIO;
	}

	ACPI_FREE(obj);
	return 0;
}

static int ucsi_acpi_read_version(struct ucsi *ucsi, u16 *version)
{
	struct ucsi_acpi *ua = ucsi_get_drvdata(ucsi);
	int ret;

	ret = ucsi_acpi_dsm(ua, UCSI_DSM_FUNC_READ);
	if (ret)
		return ret;

	memcpy(version, ua->base + UCSI_VERSION, sizeof(*version));

	return 0;
}

static int ucsi_acpi_read_cci(struct ucsi *ucsi, u32 *cci)
{
	struct ucsi_acpi *ua = ucsi_get_drvdata(ucsi);

	memcpy(cci, ua->base + UCSI_CCI, sizeof(*cci));

	return 0;
}

static int ucsi_acpi_poll_cci(struct ucsi *ucsi, u32 *cci)
{
	struct ucsi_acpi *ua = ucsi_get_drvdata(ucsi);
	int ret;

	ret = ucsi_acpi_dsm(ua, UCSI_DSM_FUNC_READ);
	if (ret)
		return ret;

	return ucsi_acpi_read_cci(ucsi, cci);
}

static int ucsi_acpi_read_message_in(struct ucsi *ucsi, void *val, size_t val_len)
{
	struct ucsi_acpi *ua = ucsi_get_drvdata(ucsi);

	memcpy(val, ua->base + UCSI_MESSAGE_IN, val_len);

	return 0;
}

static int ucsi_acpi_write_message_out(struct ucsi *ucsi, void *data, size_t data_len)
{
	struct ucsi_acpi *ua = ucsi_get_drvdata(ucsi);

	if (!data || !data_len)
		return -EINVAL;

	if (ucsi->version <= UCSI_VERSION_1_2)
		memcpy(ua->base + UCSI_MESSAGE_OUT, data, data_len);
	else
		memcpy(ua->base + UCSIv2_MESSAGE_OUT, data, data_len);

	return 0;
}

static int ucsi_acpi_async_control(struct ucsi *ucsi, u64 command)
{
	struct ucsi_acpi *ua = ucsi_get_drvdata(ucsi);

	memcpy(ua->base + UCSI_CONTROL, &command, sizeof(command));
	ua->cmd = command;
	ua->cmd_time = jiffies;

	return ucsi_acpi_dsm(ua, UCSI_DSM_FUNC_WRITE);
}

static const struct ucsi_operations ucsi_acpi_ops = {
	.read_version = ucsi_acpi_read_version,
	.read_cci = ucsi_acpi_read_cci,
	.poll_cci = ucsi_acpi_poll_cci,
	.read_message_in = ucsi_acpi_read_message_in,
	.write_message_out = ucsi_acpi_write_message_out,
	.sync_control = ucsi_sync_control_common,
	.async_control = ucsi_acpi_async_control
};

static int ucsi_acer_read_version(struct ucsi *ucsi, u16 *version)
{
	struct ucsi_acpi *ua = ucsi_get_drvdata(ucsi);
	int ret;

	ret = ucsi_acpi_read_version(ucsi, version);
	if (ret)
		return ret;

	if (!*version) {
		dev_warn(ua->dev, "UCSI version is zero, assuming 1.2\n");
		*version = UCSI_VERSION_1_2;
	}

	return 0;
}

static const struct ucsi_operations ucsi_acer_ops = {
	.read_version = ucsi_acer_read_version,
	.read_cci = ucsi_acpi_read_cci,
	.poll_cci = ucsi_acpi_poll_cci,
	.read_message_in = ucsi_acpi_read_message_in,
	.write_message_out = ucsi_acpi_write_message_out,
	.sync_control = ucsi_sync_control_common,
	.async_control = ucsi_acpi_async_control
};

static int ucsi_hp_read_version(struct ucsi *ucsi, u16 *version)
{
	struct ucsi_acpi *ua = ucsi_get_drvdata(ucsi);
	int ret;

	ret = ucsi_acpi_read_version(ucsi, version);
	if (ret)
		return ret;

	/* Firmware fills in VERSION (1.0) only after the first command completes */
	if (!*version) {
		dev_warn(ua->dev, "UCSI version is zero, assuming 1.0\n");
		*version = UCSI_VERSION_1_0;
	}

	return 0;
}

static const struct ucsi_operations ucsi_hp_ops = {
	.read_version = ucsi_hp_read_version,
	.read_cci = ucsi_acpi_read_cci,
	.poll_cci = ucsi_acpi_poll_cci,
	.read_message_in = ucsi_acpi_read_message_in,
	.write_message_out = ucsi_acpi_write_message_out,
	.sync_control = ucsi_sync_control_common,
	.async_control = ucsi_acpi_async_control
};

static int ucsi_gram_sync_control(struct ucsi *ucsi, u64 command, u32 *cci,
				  void *val, size_t len, void *msg_out,
				  size_t msg_out_size)
{
	u16 bogus_change = UCSI_CONSTAT_POWER_LEVEL_CHANGE |
			   UCSI_CONSTAT_PDOS_CHANGE;
	struct ucsi_acpi *ua = ucsi_get_drvdata(ucsi);
	int ret;

	ret = ucsi_sync_control_common(ucsi, command, cci, val, len,
				       msg_out, msg_out_size);
	if (ret < 0)
		return ret;

	if (UCSI_COMMAND(ua->cmd) == UCSI_GET_PDOS &&
	    ua->cmd & UCSI_GET_PDOS_PARTNER_PDO(1) &&
	    ua->cmd & UCSI_GET_PDOS_SRC_PDOS)
		ua->check_bogus_event = true;

	if (UCSI_COMMAND(ua->cmd) == UCSI_GET_CONNECTOR_STATUS &&
	    ua->check_bogus_event) {
		/* Clear the bogus change */
		if (*(u16 *)val == bogus_change)
			*(u16 *)val = 0;

		ua->check_bogus_event = false;
	}

	return ret;
}

static const struct ucsi_operations ucsi_gram_ops = {
	.read_version = ucsi_acpi_read_version,
	.read_cci = ucsi_acpi_read_cci,
	.poll_cci = ucsi_acpi_poll_cci,
	.read_message_in = ucsi_acpi_read_message_in,
	.sync_control = ucsi_gram_sync_control,
	.async_control = ucsi_acpi_async_control
};

static int ucsi_dell_sync_control(struct ucsi *ucsi, u64 command, u32 *cci,
				  void *val, size_t len, void *msg_out,
				  size_t msg_out_size)
{
	int ret;

	ret = ucsi_sync_control_common(ucsi, command, cci, val, len,
				       msg_out, msg_out_size);
	if (ret < 0)
		return ret;

	if (UCSI_COMMAND(command) == UCSI_GET_CAPABILITY && val) {
		struct ucsi_capability *cap = val;

		if (cap->features & UCSI_CAP_ALT_MODE_DETAILS) {
			dev_warn(ucsi->dev,
				 "Firmware bug: broken altmode details reporting, disabling\n");
			cap->features &= ~UCSI_CAP_ALT_MODE_DETAILS;
		}
	}

	return ret;
}

static const struct ucsi_operations ucsi_dell_ops = {
	.read_version = ucsi_acpi_read_version,
	.read_cci = ucsi_acpi_read_cci,
	.poll_cci = ucsi_acpi_poll_cci,
	.read_message_in = ucsi_acpi_read_message_in,
	.sync_control = ucsi_dell_sync_control,
	.async_control = ucsi_acpi_async_control
};

/*
 * ASUS ExpertBook B3405CCA
 *
 * The EC puts CCI and MESSAGE_IN into a mailbox and raises an event, usually
 * one for "busy" and one for the answer about 20 ms later. The BIOS method for
 * this event (_Q79) copies MESSAGE_IN, then CCI, and clears CCI in the mailbox.
 * Nothing keeps the EC from writing there at the same time, so an answer can be
 *
 * - erased. What is left is an empty CCI, or one with only a connector change.
 * - copied too early. The first event already has the answer, but MESSAGE_IN can
 *   be empty, and the second event has only a connector change.
 *
 * The command has to be sent again then, but the EC ignores it as long as there
 * is a connector change that is not acknowledged. So acknowledge every change
 * with the answer that reports it, and keep it in changes for the core.
 *
 * The EC also reports a change after every GET_CONNECTOR_STATUS, and the change
 * bits in the status are always set. The core reads the status again one second
 * after a connect change, so that would never end. Ignore the change if the
 * status is the same as before.
 */
#define UCSI_EXPERTBOOK_PORTS		2
#define UCSI_EXPERTBOOK_TRIES		10
#define UCSI_EXPERTBOOK_ANSWER_MS	300	/* it usually takes 30 to 40 ms */
#define UCSI_EXPERTBOOK_BUSY_MS		3000
#define UCSI_EXPERTBOOK_EARLY_MS	60

static void ucsi_expertbook_add_change(struct ucsi_acpi *ua, u32 cci)
{
	u32 con = UCSI_CCI_CONNECTOR(cci);

	if (!(cci & UCSI_CCI_BUSY) && con && con <= UCSI_EXPERTBOOK_PORTS)
		ua->eb.changes |= BIT(con);
}

/* The core looks for a connector change here at the end of its init. */
static int ucsi_expertbook_read_cci(struct ucsi *ucsi, u32 *cci)
{
	struct ucsi_acpi *ua = ucsi_get_drvdata(ucsi);
	unsigned long changes = READ_ONCE(ua->eb.changes);

	*cci = changes ? __ffs(changes) << 1 : 0;

	return 0;
}

static void ucsi_expertbook_report_change(struct ucsi_acpi *ua)
{
	u32 cci;

	ucsi_expertbook_read_cci(ua->ucsi, &cci);
	if (cci)
		ucsi_connector_change(ua->ucsi, UCSI_CCI_CONNECTOR(cci));
}

static void ucsi_expertbook_notify(struct ucsi_acpi *ua)
{
	struct ucsi_expertbook *eb = &ua->eb;
	u32 cci;

	ucsi_acpi_read_cci(ua->ucsi, &cci);

	scoped_guard(spinlock, &eb->lock) {
		if (eb->waiting) {
			kfifo_put(&eb->events, cci);
			wake_up(&eb->wait);
			return;
		}
		ucsi_expertbook_add_change(ua, cci);
	}

	ucsi_expertbook_report_change(ua);
}

/*
 * The core uses this only for a reset. Its answer can be erased, too. The core
 * sends the reset again if the PPM is busy.
 */
static int ucsi_expertbook_poll_cci(struct ucsi *ucsi, u32 *cci)
{
	struct ucsi_acpi *ua = ucsi_get_drvdata(ucsi);
	int ret;

	ret = ucsi_acpi_poll_cci(ucsi, cci);
	if (ret)
		return ret;

	if (!*cci && time_after(jiffies, ua->cmd_time +
				msecs_to_jiffies(UCSI_EXPERTBOOK_ANSWER_MS)))
		*cci = UCSI_CCI_BUSY;

	return 0;
}

/* Returns the CCI of the answer, or 0 if it got lost. */
static u32 ucsi_expertbook_send(struct ucsi_acpi *ua, u64 command, bool data)
{
	bool ack = UCSI_COMMAND(command) == UCSI_ACK_CC_CI;
	u32 done = ack ? UCSI_CCI_ACK_COMPLETE : UCSI_CCI_COMMAND_COMPLETE;
	unsigned int timeout = UCSI_EXPERTBOOK_ANSWER_MS;
	struct ucsi_expertbook *eb = &ua->eb;
	bool busy = false;
	u32 early = 0;
	u32 cci;

	while (kfifo_get(&eb->events, &cci))
		ucsi_expertbook_add_change(ua, cci);

	if (ucsi_acpi_async_control(ua->ucsi, command))
		return 0;

	while (wait_event_timeout(eb->wait, kfifo_get(&eb->events, &cci),
				  msecs_to_jiffies(timeout))) {
		if (cci & UCSI_CCI_BUSY) {
			busy = true;
			timeout = UCSI_EXPERTBOOK_BUSY_MS;
			continue;
		}

		ucsi_expertbook_add_change(ua, cci);

		if (cci & done) {
			if (ack || busy ||
			    cci & (UCSI_CCI_ERROR | UCSI_CCI_NOT_SUPPORTED))
				return cci;

			early = cci;
			if (UCSI_CCI_CONNECTOR(cci))
				break;
			timeout = UCSI_EXPERTBOOK_EARLY_MS;
		} else if (cci && cci == (cci & GENMASK(7, 1))) {
			if (!early)
				return 0;

			early |= cci;
			break;
		}
	}

	if (early && !data)
		return early;

	/* There are no events while the notifications are off. */
	if (!early && !ucsi_acpi_poll_cci(ua->ucsi, &cci) &&
	    cci & done && !(cci & UCSI_CCI_BUSY))
		return cci;

	/* The next ACK may cover a change that was erased, too. */
	if (!UCSI_CCI_CONNECTOR(early))
		eb->changes |= GENMASK(UCSI_EXPERTBOOK_PORTS, 1);

	return 0;
}

static int ucsi_expertbook_sync_control(struct ucsi *ucsi, u64 command, u32 *cci,
					void *val, size_t len, void *msg_out,
					size_t msg_out_size)
{
	struct ucsi_acpi *ua = ucsi_get_drvdata(ucsi);
	bool ack = UCSI_COMMAND(command) == UCSI_ACK_CC_CI;
	struct ucsi_expertbook *eb = &ua->eb;
	u32 con = UCSI_DEFAULT_GET_CONNECTOR_NUMBER(command);
	void *msg_in = ua->base + UCSI_MESSAGE_IN;
	u32 answer, event;
	size_t size;
	int ret;
	int i;

	if (msg_out && msg_out_size) {
		ret = ucsi_acpi_write_message_out(ucsi, msg_out, msg_out_size);
		if (ret)
			return ret;
	}

	scoped_guard(spinlock, &eb->lock)
		eb->waiting = true;

	for (i = 0; i < UCSI_EXPERTBOOK_TRIES; i++) {
		if (ack && eb->ack_change)
			command |= UCSI_ACK_CONNECTOR_CHANGE;

		answer = ucsi_expertbook_send(ua, command, val);
		if (answer)
			break;

		dev_dbg(ua->dev, "no answer to command %#llx\n", command);

		if (ack)
			eb->ack_change = true;
		else
			ucsi_expertbook_send(ua, UCSI_ACK_CC_CI |
					     UCSI_ACK_CONNECTOR_CHANGE, false);
	}

	/* The core does not acknowledge a change that it did not ask for. */
	eb->ack_change = UCSI_CCI_CONNECTOR(answer);

	if (answer & UCSI_CCI_COMMAND_COMPLETE && val) {
		size = min_t(size_t, UCSI_CCI_LENGTH(answer), len);

		/* val still has the last status. It starts with the change bits. */
		if (UCSI_COMMAND(command) == UCSI_GET_CONNECTOR_STATUS &&
		    con <= UCSI_EXPERTBOOK_PORTS && size > sizeof(u16) &&
		    !memcmp(val + sizeof(u16), msg_in + sizeof(u16),
			    size - sizeof(u16)))
			eb->changes &= ~BIT(con);

		ucsi_acpi_read_message_in(ucsi, val, len);
	}

	scoped_guard(spinlock, &eb->lock) {
		while (kfifo_get(&eb->events, &event))
			ucsi_expertbook_add_change(ua, event);
		eb->waiting = false;
	}

	ucsi_expertbook_report_change(ua);

	if (cci)
		*cci = answer;

	return answer ? 0 : -ETIMEDOUT;
}

static const struct ucsi_operations ucsi_expertbook_ops = {
	.read_version = ucsi_acpi_read_version,
	.read_cci = ucsi_expertbook_read_cci,
	.poll_cci = ucsi_expertbook_poll_cci,
	.read_message_in = ucsi_acpi_read_message_in,
	.write_message_out = ucsi_acpi_write_message_out,
	.sync_control = ucsi_expertbook_sync_control,
	.async_control = ucsi_acpi_async_control
};

static const struct dmi_system_id ucsi_acpi_quirks[] = {
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Acer"),
			DMI_MATCH(DMI_PRODUCT_NAME, "Nitro ANV15-41"),
		},
		.driver_data = (void *)&ucsi_acer_ops,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "ASUSTeK COMPUTER INC."),
			DMI_MATCH(DMI_BOARD_NAME, "GX650PI"),
		},
		.driver_data = (void *)&ucsi_acer_ops,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "ASUSTeK COMPUTER INC."),
			DMI_MATCH(DMI_BOARD_NAME, "B3405CCA"),
		},
		.driver_data = (void *)&ucsi_expertbook_ops,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "HP"),
			DMI_MATCH(DMI_BOARD_NAME, "8ED9"),
		},
		.driver_data = (void *)&ucsi_hp_ops,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "LG Electronics"),
			DMI_MATCH(DMI_PRODUCT_FAMILY, "LG gram PC"),
			DMI_MATCH(DMI_PRODUCT_NAME, "90Q"),
		},
		.driver_data = (void *)&ucsi_gram_ops,
	},
	{
		.ident = "Dell XPS",
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Dell Inc."),
			DMI_MATCH(DMI_PRODUCT_NAME, "XPS"),
		},
		.driver_data = (void *)&ucsi_dell_ops,
	},
	{ }
};

static void ucsi_acpi_notify(acpi_handle handle, u32 event, void *data)
{
	struct ucsi_acpi *ua = data;
	u32 cci;
	int ret;

	if (ua->ucsi->ops == &ucsi_expertbook_ops) {
		ucsi_expertbook_notify(ua);
		return;
	}

	ret = ua->ucsi->ops->read_cci(ua->ucsi, &cci);
	if (ret)
		return;

	ucsi_notify_common(ua->ucsi, cci);
}

static int ucsi_acpi_probe(struct platform_device *pdev)
{
	struct acpi_device *adev = ACPI_COMPANION(&pdev->dev);
	const struct ucsi_operations *ops = &ucsi_acpi_ops;
	const struct dmi_system_id *id;
	struct ucsi_acpi *ua;
	struct resource *res;
	acpi_status status;
	int ret;

	if (adev->dep_unmet)
		return -EPROBE_DEFER;

	ua = devm_kzalloc_obj(&pdev->dev, *ua);
	if (!ua)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		dev_err(&pdev->dev, "missing memory resource\n");
		return -ENODEV;
	}

	ua->base = devm_memremap(&pdev->dev, res->start, resource_size(res), MEMREMAP_WB);
	if (IS_ERR(ua->base))
		return PTR_ERR(ua->base);

	ret = guid_parse(UCSI_DSM_UUID, &ua->guid);
	if (ret)
		return ret;

	ua->dev = &pdev->dev;

	spin_lock_init(&ua->eb.lock);
	init_waitqueue_head(&ua->eb.wait);
	INIT_KFIFO(ua->eb.events);

	id = dmi_first_match(ucsi_acpi_quirks);
	if (id)
		ops = id->driver_data;

	ua->ucsi = ucsi_create(&pdev->dev, ops);
	if (IS_ERR(ua->ucsi))
		return PTR_ERR(ua->ucsi);

	ucsi_set_drvdata(ua->ucsi, ua);

	status = acpi_install_notify_handler(ACPI_HANDLE(&pdev->dev),
					     ACPI_DEVICE_NOTIFY,
					     ucsi_acpi_notify, ua);
	if (ACPI_FAILURE(status)) {
		dev_err(&pdev->dev, "failed to install notify handler\n");
		ucsi_destroy(ua->ucsi);
		return -ENODEV;
	}

	ret = ucsi_register(ua->ucsi);
	if (ret) {
		acpi_remove_notify_handler(ACPI_HANDLE(&pdev->dev),
					   ACPI_DEVICE_NOTIFY,
					   ucsi_acpi_notify);
		ucsi_destroy(ua->ucsi);
		return ret;
	}

	platform_set_drvdata(pdev, ua);

	return 0;
}

static void ucsi_acpi_remove(struct platform_device *pdev)
{
	struct ucsi_acpi *ua = platform_get_drvdata(pdev);

	ucsi_unregister(ua->ucsi);
	ucsi_destroy(ua->ucsi);

	acpi_remove_notify_handler(ACPI_HANDLE(&pdev->dev), ACPI_DEVICE_NOTIFY,
				   ucsi_acpi_notify);
}

static int ucsi_acpi_suspend(struct device *dev)
{
	struct ucsi_acpi *ua = dev_get_drvdata(dev);

	return ucsi_suspend(ua->ucsi);
}

static int ucsi_acpi_resume(struct device *dev)
{
	struct ucsi_acpi *ua = dev_get_drvdata(dev);

	return ucsi_resume(ua->ucsi);
}

static DEFINE_SIMPLE_DEV_PM_OPS(ucsi_acpi_pm_ops, ucsi_acpi_suspend,
				ucsi_acpi_resume);

static const struct acpi_device_id ucsi_acpi_match[] = {
	{ "PNP0CA0", 0 },
	{ },
};
MODULE_DEVICE_TABLE(acpi, ucsi_acpi_match);

static struct platform_driver ucsi_acpi_platform_driver = {
	.driver = {
		.name = "ucsi_acpi",
		.pm = pm_ptr(&ucsi_acpi_pm_ops),
		.acpi_match_table = ACPI_PTR(ucsi_acpi_match),
	},
	.probe = ucsi_acpi_probe,
	.remove = ucsi_acpi_remove,
};

module_platform_driver(ucsi_acpi_platform_driver);

MODULE_AUTHOR("Heikki Krogerus <heikki.krogerus@linux.intel.com>");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("UCSI ACPI driver");
