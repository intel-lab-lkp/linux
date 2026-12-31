// SPDX-License-Identifier: GPL-2.0
/*
 * I2C bus master arbiter driver for the NXP PCA9641
 *
 * Copyright (C) 2026 Shiv Prakash Gupta <shivprakash.gupta@nxp.com>
 * Based on i2c-mux-pca9541.c by Guenter Roeck <linux@roeck-us.net>
 *
 * Datasheet: https://www.nxp.com/docs/en/data-sheet/PCA9641.pdf
 */

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/i2c-mux.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/regulator/consumer.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#define PCA9641_ID		0x00
#define PCA9641_CONTR		0x01
#define PCA9641_RT		0x03
#define PCA9641_INT_STATUS	0x04
#define PCA9641_INT_MSK		0x05

#define PCA9641_CTL_LOCK_REQ	BIT(0)
#define PCA9641_CTL_LOCK_GRANT	BIT(1)
#define PCA9641_CTL_BUS_CONNECT	BIT(2)

#define PCA9641_INTS_BUS_LOST	BIT(1)
#define PCA9641_INTS_LOCK_GRANT	BIT(2)
#define PCA9641_INTS_ARB	(PCA9641_INTS_BUS_LOST | PCA9641_INTS_LOCK_GRANT)
#define PCA9641_MSK_ALL		GENMASK(6, 0)
#define PCA9641_MSK_GRANT_ONLY	(PCA9641_MSK_ALL & ~PCA9641_INTS_LOCK_GRANT)

#define PCA9641_ID_MAGIC	0x38
#define PCA9641_POLL_US		1000
#define PCA9641_IRQ_CHECK_MS	50
#define PCA9641_RECOVERY_MIN_MS	100
#define PCA9641_RECOVERY_MAX_MS	30000

enum pca9641_irq_state {
	PCA9641_POLL,
	PCA9641_IDLE,
	PCA9641_ARMED,
	PCA9641_FIRED,
	PCA9641_LATE,
};

struct pca9641 {
	struct i2c_client *client;
	wait_queue_head_t wait;
	struct delayed_work recovery_work;
	atomic_t irq_state;
	unsigned int recovery_ms;
	bool irq_level;
	bool irq_requested;
	bool stopping;
	bool selected;
	bool release_pending;
	bool irq_cleanup_pending;
};

/* The mux core holds the parent adapter lock around select and deselect. */
static int pca9641_reg_write(struct i2c_client *client, u8 reg, u8 val)
{
	union i2c_smbus_data data = { .byte = val };

	return __i2c_smbus_xfer(client->adapter, client->addr, client->flags,
				I2C_SMBUS_WRITE, reg, I2C_SMBUS_BYTE_DATA,
				&data);
}

static int pca9641_reg_read(struct i2c_client *client, u8 reg)
{
	union i2c_smbus_data data;
	int ret;

	ret = __i2c_smbus_xfer(client->adapter, client->addr, client->flags,
			       I2C_SMBUS_READ, reg, I2C_SMBUS_BYTE_DATA,
			       &data);
	return ret ?: data.byte;
}

/* No atomic transfers: the arbiter can wait for an external master. */
static bool pca9641_cannot_sleep(void)
{
	return irqs_disabled() ||
	       (IS_ENABLED(CONFIG_PREEMPT_COUNT) && !preemptible());
}

/* Retain failure state because the mux core may discard deselect errors. */
static int pca9641_release_bus(struct pca9641 *data, bool retry)
{
	struct i2c_client *client = data->client;
	int ret;

	ret = pca9641_reg_write(client, PCA9641_CONTR, 0);
	if (ret && retry)
		ret = pca9641_reg_write(client, PCA9641_CONTR, 0);
	data->release_pending = !!ret;
	if (ret)
		dev_err_ratelimited(&client->dev,
				    "Failed to release bus: %d\n", ret);
	return ret;
}

static int pca9641_mask_irqs(struct pca9641 *data)
{
	struct i2c_client *client = data->client;
	int ret;

	data->irq_cleanup_pending = true;
	ret = pca9641_reg_write(client, PCA9641_INT_MSK, PCA9641_MSK_ALL);
	if (ret)
		return ret;

	ret = pca9641_reg_write(client, PCA9641_INT_STATUS, PCA9641_INTS_ARB);
	if (!ret)
		data->irq_cleanup_pending = false;
	return ret;
}

/*
 * Keep trying to release the peer, but back off on persistent faults.
 * All accesses to the pending flags and delay hold the parent bus lock.
 */
static void pca9641_schedule_recovery(struct pca9641 *data)
{
	if (!data->release_pending && !data->irq_cleanup_pending) {
		if (data->recovery_ms != PCA9641_RECOVERY_MIN_MS) {
			cancel_delayed_work(&data->recovery_work);
			data->recovery_ms = PCA9641_RECOVERY_MIN_MS;
		}
		return;
	}

	if (queue_delayed_work(system_freezable_wq, &data->recovery_work,
			       msecs_to_jiffies(data->recovery_ms)))
		data->recovery_ms = min(data->recovery_ms * 2,
					(unsigned int)PCA9641_RECOVERY_MAX_MS);
}

static void pca9641_recovery_work(struct work_struct *work)
{
	struct pca9641 *data = container_of(to_delayed_work(work),
					   struct pca9641, recovery_work);
	struct i2c_client *client = data->client;
	int ret;

	i2c_lock_bus(client->adapter, I2C_LOCK_SEGMENT);
	if (data->stopping)
		goto unlock;

	if (data->irq_cleanup_pending) {
		ret = pca9641_mask_irqs(data);
		if (ret)
			dev_err_ratelimited(&client->dev,
					    "Failed to mask/clear IRQ: %d\n", ret);
	}
	if (data->release_pending)
		pca9641_release_bus(data, false);
	pca9641_schedule_recovery(data);
unlock:
	i2c_unlock_bus(client->adapter, I2C_LOCK_SEGMENT);
}

/*
 * Gate grant interrupts at the chip. The thread wakes the parent-locked
 * selector without touching I2C. For level IRQs, keep the oneshot mask
 * until the selector has attempted to quiesce the sticky source.
 */
static irqreturn_t pca9641_irq_thread(int irq, void *dev_id)
{
	struct pca9641 *data = dev_id;
	int state;

	state = atomic_cmpxchg(&data->irq_state, PCA9641_ARMED, PCA9641_FIRED);
	if (state == PCA9641_ARMED) {
		wake_up(&data->wait);
		if (data->irq_level)
			wait_event(data->wait,
				   atomic_read(&data->irq_state) != PCA9641_FIRED);
	} else if (data->irq_level) {
		/*
		 * One IRQ can race disarming. Repeated idle levels have no
		 * waiter to silence them, so fall back until the next probe.
		 */
		if (state == PCA9641_IDLE) {
			atomic_cmpxchg(&data->irq_state, PCA9641_IDLE, PCA9641_LATE);
		} else if (state == PCA9641_LATE &&
			   atomic_cmpxchg(&data->irq_state, PCA9641_LATE,
					  PCA9641_POLL) == PCA9641_LATE) {
			disable_irq_nosync(irq);
			dev_warn(&data->client->dev, "Repeated idle IRQs, using polling\n");
		}
	}

	return IRQ_HANDLED;
}

/* The IRQ thread can switch to polling concurrently with select. */
static bool pca9641_arm_irq(struct pca9641 *data)
{
	int state = atomic_read(&data->irq_state);

	do {
		if (state == PCA9641_POLL)
			return false;
	} while (!atomic_try_cmpxchg(&data->irq_state, &state, PCA9641_ARMED));

	return true;
}

/* A wakeup only asks us to sample CONTR again. */
static int pca9641_wait_grant(struct pca9641 *data, ktime_t deadline,
			      bool irq_armed)
{
	unsigned long wait;
	s64 remaining;
	int ctrl;

	for (;;) {
		ctrl = pca9641_reg_read(data->client, PCA9641_CONTR);
		if (ctrl < 0)
			return ctrl;
		if (ctrl & PCA9641_CTL_LOCK_GRANT)
			return 0;

		remaining = ktime_us_delta(deadline, ktime_get());
		if (remaining <= 0)
			return -ETIMEDOUT;

		if (!irq_armed) {
			usleep_range(PCA9641_POLL_US, PCA9641_POLL_US + 500);
			continue;
		}

		/* A grant signalled during the read satisfies this immediately. */
		wait = usecs_to_jiffies(min_t(s64, remaining,
					      PCA9641_IRQ_CHECK_MS * 1000));
		if (!wait_event_timeout(data->wait,
					atomic_read(&data->irq_state) == PCA9641_FIRED,
					max(1UL, wait)))
			continue;

		/* A spurious level wake leaves the thread masked until cleanup. */
		if (data->irq_level)
			irq_armed = false;
		else
			atomic_set(&data->irq_state, PCA9641_ARMED);
	}
}

static int pca9641_select_chan(struct i2c_mux_core *muxc, u32 chan)
{
	struct pca9641 *data = i2c_mux_priv(muxc);
	struct i2c_client *client = data->client;
	int ret, cleanup_ret, ctrl;
	bool irq_armed = false;
	ktime_t deadline;

	/* Deselect may run even when select fails; neither may sleep here. */
	if (pca9641_cannot_sleep())
		return -EOPNOTSUPP;

	if (data->stopping)
		return -ESHUTDOWN;

	data->selected = false;
	if (data->release_pending) {
		ret = pca9641_release_bus(data, true);
		if (ret) {
			pca9641_schedule_recovery(data);
			return ret;
		}
	}

	if (data->irq_cleanup_pending) {
		ret = pca9641_mask_irqs(data);
		if (ret) {
			pca9641_schedule_recovery(data);
			return ret;
		}
	}
	pca9641_schedule_recovery(data);

	/* RT=0 disables the reserve timer; release explicitly after STOP. */
	ret = pca9641_reg_write(client, PCA9641_RT, 0);
	if (ret)
		return ret;

	deadline = ktime_add_ms(ktime_get(),
				jiffies_to_msecs(max(1, client->adapter->timeout)));
	/* Clear optional disconnect, priority and initialization controls. */
	data->release_pending = true;
	ret = pca9641_reg_write(client, PCA9641_CONTR, PCA9641_CTL_LOCK_REQ);
	if (ret)
		goto release;

	ctrl = pca9641_reg_read(client, PCA9641_CONTR);
	if (ctrl < 0) {
		ret = ctrl;
		goto release;
	}

	/* An uncontended request needs neither IRQ setup nor IRQ cleanup. */
	if (!(ctrl & PCA9641_CTL_LOCK_GRANT)) {
		if (ktime_compare(ktime_get(), deadline) >= 0) {
			ret = -ETIMEDOUT;
			goto release;
		}

		irq_armed = pca9641_arm_irq(data);
		if (irq_armed) {
			/* Clear a stale grant. The wait loop rechecks CONTR. */
			ret = pca9641_reg_write(client, PCA9641_INT_STATUS,
						PCA9641_INTS_ARB);
			if (!ret) {
				data->irq_cleanup_pending = true;
				ret = pca9641_reg_write(client, PCA9641_INT_MSK,
							PCA9641_MSK_GRANT_ONLY);
			}
		}

		if (!ret)
			ret = pca9641_wait_grant(data, deadline, irq_armed);
	}

	if (irq_armed) {
		cleanup_ret = pca9641_mask_irqs(data);
		/* Retry a transient fault before unmasking a level IRQ. */
		if (cleanup_ret && data->irq_level)
			cleanup_ret = pca9641_mask_irqs(data);

		/* Always release the oneshot thread, even on an I2C fault. */
		atomic_set(&data->irq_state, PCA9641_IDLE);
		wake_up(&data->wait);
		if (cleanup_ret) {
			dev_err_ratelimited(&client->dev,
					    "Failed to mask/clear IRQ: %d\n", cleanup_ret);
			if (!ret)
				ret = cleanup_ret;
		}
	}
	if (ret)
		goto release;

	ret = pca9641_reg_write(client, PCA9641_CONTR,
				PCA9641_CTL_LOCK_REQ | PCA9641_CTL_BUS_CONNECT);
	if (ret)
		goto release;

	ctrl = pca9641_reg_read(client, PCA9641_CONTR);
	if (ctrl < 0) {
		ret = ctrl;
		goto release;
	}
	if ((ctrl & (PCA9641_CTL_LOCK_REQ | PCA9641_CTL_LOCK_GRANT |
		     PCA9641_CTL_BUS_CONNECT)) !=
	    (PCA9641_CTL_LOCK_REQ | PCA9641_CTL_LOCK_GRANT |
	     PCA9641_CTL_BUS_CONNECT)) {
		ret = -EIO;
		goto release;
	}

	data->selected = true;
	return 0;

release:
	if (data->release_pending)
		pca9641_release_bus(data, true);
	pca9641_schedule_recovery(data);
	return ret;
}

static int pca9641_release_chan(struct i2c_mux_core *muxc, u32 chan)
{
	struct pca9641 *data = i2c_mux_priv(muxc);
	int ret;

	if (pca9641_cannot_sleep())
		return -EOPNOTSUPP;

	/* The mux core calls deselect even after a failed select. */
	if (!data->selected)
		return 0;

	data->selected = false;
	ret = pca9641_release_bus(data, true);
	pca9641_schedule_recovery(data);
	return ret;
}

/* Serialize shutdown with live child adapters and queued recovery. */
static void pca9641_cleanup(struct pca9641 *data)
{
	struct i2c_client *client = data->client;
	int ret;

	i2c_lock_bus(client->adapter, I2C_LOCK_SEGMENT);
	if (data->stopping) {
		i2c_unlock_bus(client->adapter, I2C_LOCK_SEGMENT);
		return;
	}
	data->stopping = true;

	ret = pca9641_mask_irqs(data);
	if (ret)
		ret = pca9641_mask_irqs(data);
	if (ret)
		dev_warn(&client->dev, "Failed to mask/clear IRQ: %d\n", ret);
	pca9641_release_bus(data, true);
	i2c_unlock_bus(client->adapter, I2C_LOCK_SEGMENT);

	/* A worker waiting for this lock will see stopping and exit. */
	cancel_delayed_work_sync(&data->recovery_work);
	if (data->irq_requested) {
		devm_free_irq(&client->dev, client->irq, data);
		data->irq_requested = false;
	}
}

static int pca9641_request_irq(struct pca9641 *data)
{
	struct i2c_client *client = data->client;
	unsigned long flags = IRQF_ONESHOT;
	unsigned int type;
	int ret;

	if (client->irq <= 0)
		return 0;

	type = irq_get_trigger_type(client->irq);
	if (type != IRQ_TYPE_LEVEL_LOW && type != IRQ_TYPE_EDGE_FALLING) {
		dev_warn(&client->dev, "Unsupported IRQ trigger, using polling\n");
		return 0;
	}

	data->irq_level = type == IRQ_TYPE_LEVEL_LOW;
	if (data->irq_level)
		flags |= IRQF_NO_AUTOEN;
	atomic_set(&data->irq_state, PCA9641_IDLE);
	ret = devm_request_threaded_irq(&client->dev, client->irq, NULL,
					pca9641_irq_thread, flags,
					dev_name(&client->dev), data);
	if (ret) {
		atomic_set(&data->irq_state, PCA9641_POLL);
		if (ret == -EPROBE_DEFER)
			return ret;
		dev_warn(&client->dev, "Failed to request IRQ (%d), polling instead\n",
			 ret);
	} else {
		data->irq_requested = true;
		if (data->irq_level) {
			irq_set_status_flags(client->irq, IRQ_DISABLE_UNLAZY);
			enable_irq(client->irq);
		}
	}

	return 0;
}

static int pca9641_probe(struct i2c_client *client)
{
	struct i2c_adapter *adap = client->adapter;
	struct device *dev = &client->dev;
	struct i2c_mux_core *muxc;
	struct gpio_desc *reset;
	int id, ret, release_ret;
	struct pca9641 *data;

	if (!i2c_check_functionality(adap, I2C_FUNC_SMBUS_BYTE_DATA))
		return -EOPNOTSUPP;

	ret = devm_regulator_get_enable(dev, "vdd");
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable VDD\n");

	/* RESET affects both masters. Deassert it without pulsing it. */
	reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(reset))
		return dev_err_probe(dev, PTR_ERR(reset), "Failed to deassert RESET\n");

	/* tREC;STA is 155 us after power-on and 90 us after RESET. */
	usleep_range(155, 250);

	id = i2c_smbus_read_byte_data(client, PCA9641_ID);
	if (id < 0)
		return dev_err_probe(dev, id, "Failed to read ID\n");
	if (id != PCA9641_ID_MAGIC)
		return dev_err_probe(dev, -ENODEV, "Unexpected ID 0x%02x\n", id);

	muxc = i2c_mux_alloc(adap, dev, 1, sizeof(*data),
			     I2C_MUX_ARBITRATOR, pca9641_select_chan,
			     pca9641_release_chan);
	if (!muxc)
		return -ENOMEM;

	data = i2c_mux_priv(muxc);
	data->client = client;
	atomic_set(&data->irq_state, PCA9641_POLL);
	data->recovery_ms = PCA9641_RECOVERY_MIN_MS;
	init_waitqueue_head(&data->wait);
	INIT_DELAYED_WORK(&data->recovery_work, pca9641_recovery_work);
	i2c_set_clientdata(client, muxc);

	i2c_lock_bus(adap, I2C_LOCK_SEGMENT);
	ret = pca9641_mask_irqs(data);
	release_ret = pca9641_release_bus(data, true);
	if (!ret)
		ret = release_ret;
	if (!ret)
		ret = pca9641_reg_write(client, PCA9641_RT, 0);
	i2c_unlock_bus(adap, I2C_LOCK_SEGMENT);
	if (ret) {
		pca9641_cleanup(data);
		return dev_err_probe(dev, ret, "Failed to initialize arbiter\n");
	}

	ret = pca9641_request_irq(data);
	if (ret)
		return ret;

	ret = i2c_mux_add_adapter(muxc, 0, 0);
	if (ret) {
		pca9641_cleanup(data);
		return ret;
	}

	return 0;
}

static void pca9641_remove(struct i2c_client *client)
{
	struct i2c_mux_core *muxc = i2c_get_clientdata(client);
	struct pca9641 *data = i2c_mux_priv(muxc);

	i2c_mux_del_adapters(muxc);
	pca9641_cleanup(data);
}

static void pca9641_shutdown(struct i2c_client *client)
{
	struct i2c_mux_core *muxc = i2c_get_clientdata(client);

	pca9641_cleanup(i2c_mux_priv(muxc));
}

static const struct i2c_device_id pca9641_id[] = {
	{ .name = "pca9641" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, pca9641_id);

static const struct of_device_id pca9641_of_match[] = {
	{ .compatible = "nxp,pca9641" },
	{ }
};
MODULE_DEVICE_TABLE(of, pca9641_of_match);

static struct i2c_driver pca9641_driver = {
	.driver = {
		.name = "pca9641",
		.of_match_table = pca9641_of_match,
	},
	.probe = pca9641_probe,
	.remove = pca9641_remove,
	.shutdown = pca9641_shutdown,
	.id_table = pca9641_id,
};
module_i2c_driver(pca9641_driver);

MODULE_AUTHOR("Shiv Prakash Gupta <shivprakash.gupta@nxp.com>");
MODULE_DESCRIPTION("NXP PCA9641 I2C bus master arbiter driver");
MODULE_LICENSE("GPL");
