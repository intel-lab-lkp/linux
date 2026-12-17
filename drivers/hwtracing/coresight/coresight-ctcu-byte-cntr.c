// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/coresight.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/of_irq.h>
#include <linux/pm_runtime.h>
#include <linux/uaccess.h>

#include "coresight-ctcu.h"
#include "coresight-priv.h"
#include "coresight-tmc.h"

/*
 * The byte-cntr sysfs ops are shared by all the CTCU devices, so they are
 * registered by the first CTCU with byte-cntr and removed with the last one.
 */
static DEFINE_MUTEX(byte_cntr_ops_lock);
static int byte_cntr_ops_users;

/*
 * Drop the ops user of the CTCU device, only once for each device. It's called
 * before the CTCU device is unregistered, so that the ops can't be used with a
 * device which is being freed, and again by the devres action.
 */
void ctcu_byte_cntr_put_ops(struct ctcu_drvdata *drvdata)
{
	guard(mutex)(&byte_cntr_ops_lock);
	if (!drvdata->byte_cntr_ops_held)
		return;

	drvdata->byte_cntr_ops_held = false;
	if (!--byte_cntr_ops_users)
		tmc_etr_reset_byte_cntr_sysfs_ops();
}

static void ctcu_byte_cntr_put_ops_action(void *data)
{
	ctcu_byte_cntr_put_ops(data);
}

static irqreturn_t byte_cntr_handler(int irq, void *data)
{
	struct ctcu_byte_cntr *byte_cntr_data = data;
	atomic_t *irq_cnt = &byte_cntr_data->irq_cnt;

	/*
	 * The count is only reset when the etr_buf is switched, count up to a
	 * full etr_buf so it can't overflow while no reader switches it. The
	 * reader only waits for the etr_buf to be almost full, wake it up once.
	 */
	if (atomic_read(irq_cnt) < MAX_IRQ_CNT &&
	    atomic_inc_return(irq_cnt) == MAX_IRQ_CNT - 1)
		wake_up(&byte_cntr_data->wq);

	return IRQ_HANDLED;
}

static void ctcu_cfg_byte_cntr_reg(struct ctcu_drvdata *drvdata, u32 val,
				   u32 offset)
{
	/* A one value for IRQCTRL register represents 8 bytes */
	ctcu_program_register(drvdata, val / 8, offset);
}

static struct ctcu_byte_cntr *ctcu_get_byte_cntr(struct coresight_device *ctcu,
						 struct coresight_device *etr)
{
	struct ctcu_byte_cntr *byte_cntr_data;
	struct ctcu_drvdata *drvdata;
	int port;

	/* The ETR may not be connected to a CTCU device */
	if (!ctcu)
		return NULL;

	drvdata = dev_get_drvdata(ctcu->dev.parent);
	port = coresight_get_in_port(etr, ctcu);
	if (port < 0 || port >= ETR_MAX_NUM)
		return NULL;

	byte_cntr_data = &drvdata->byte_cntr_data[port];
	/* The port is not initialized by ctcu_byte_cntr_init() */
	if (!byte_cntr_data->ctcu_drvdata)
		return NULL;

	return byte_cntr_data;
}

/*
 * tmc_byte_cntr_get_data() - reads data from the deactivated and filled buffer.
 * The byte-cntr reading work reads data from the deactivated and filled buffer.
 * The read operation waits for a buffer to become available, either filled or
 * upon timeout, and then reads trace data from the synced buffer.
 */
static ssize_t tmc_byte_cntr_get_data(struct tmc_drvdata *etr_drvdata, loff_t pos,
				      size_t len, char **bufpp)
{
	struct coresight_device *ctcu = tmc_etr_get_ctcu_device(etr_drvdata);
	struct device *dev = &etr_drvdata->csdev->dev;
	struct ctcu_byte_cntr *byte_cntr_data;
	struct etr_buf *sysfs_buf;
	atomic_t *irq_cnt;
	ssize_t actual;
	int ret, cnt;

	/* No byte-cntr read session, let the caller use the generic read */
	byte_cntr_data = ctcu_get_byte_cntr(ctcu, etr_drvdata->csdev);
	if (!byte_cntr_data || !READ_ONCE(byte_cntr_data->irq_enabled) ||
	    !READ_ONCE(byte_cntr_data->reading))
		return -EINVAL;

	/*
	 * A zero-length read must not be treated as the end of the buffer,
	 * otherwise the unread data of the current buffer would be dropped.
	 */
	if (!len)
		return 0;

	/*
	 * Serialize the readers to protect the buf_node. Like the generic read,
	 * concurrent readers of one file descriptor are not supported: the data
	 * is copied and the position is updated by tmc_read() without the lock,
	 * so they can't get a meaningful trace sequence.
	 */
	ACQUIRE(mutex_intr, read_guard)(&byte_cntr_data->read_lock);
	ret = ACQUIRE_ERR(mutex_intr, &read_guard);
	if (ret)
		return ret;

	irq_cnt = &byte_cntr_data->irq_cnt;

wait_buffer:
	if (!byte_cntr_data->buf_node) {
		ret = wait_event_interruptible_timeout(byte_cntr_data->wq,
				(atomic_read(irq_cnt) >= MAX_IRQ_CNT - 1) ||
				!READ_ONCE(byte_cntr_data->enable),
				BYTE_CNTR_TIMEOUT);
		if (ret < 0)
			return ret;
		/*
		 * The current etr_buf is almost full or timeout is triggered,
		 * so switch the buffer and mark the switched buffer as reading.
		 */
		if (READ_ONCE(byte_cntr_data->enable)) {
			/*
			 * Get the interrupt count of the current etr_buf and
			 * reset it for the next one before the switch, so the
			 * interrupts of the next etr_buf are not dropped. An
			 * interrupt raised before the switch is counted for the
			 * next etr_buf, which only makes its switch earlier.
			 */
			cnt = atomic_xchg(irq_cnt, 0);
			byte_cntr_data->buf_node =
				tmc_etr_switch_buf_node(etr_drvdata);
			if (!byte_cntr_data->buf_node) {
				/* The current etr_buf is still in use */
				atomic_add(cnt, irq_cnt);
				/*
				 * The sink has stopped, let the generic read
				 * handle the last etr_buf.
				 */
				if (coresight_get_mode(etr_drvdata->csdev) != CS_MODE_SYSFS)
					return 0;

				dev_err(dev, "Switch buffer failed for the byte-cntr\n");
				return -ENOMEM;
			}

			if (cnt >= MAX_IRQ_CNT)
				dev_warn(dev, "Data overwrite happened\n");
		} else {
			/*
			 * The byte-cntr is stopped while the sink is still
			 * running, i.e. the CTCU device is removed. The generic
			 * read can't be used then as the buffer in use is not
			 * synced yet, end the reading.
			 */
			if (coresight_get_mode(etr_drvdata->csdev) == CS_MODE_SYSFS)
				return -ENODEV;

			/* Exit byte-cntr reading */
			return 0;
		}
	}

	pos = byte_cntr_data->buf_node->pos;
	sysfs_buf = byte_cntr_data->buf_node->sysfs_buf;
	actual = tmc_etr_read_sysfs_buf(sysfs_buf, pos, len, bufpp);
	if (actual <= 0) {
		/* Reset buf_node upon reading is finished or failed */
		byte_cntr_data->buf_node->reading = false;
		byte_cntr_data->buf_node = NULL;

		/*
		 * Nothing in the buffer, waiting for the next buffer
		 * to be filled.
		 */
		if (actual == 0)
			goto wait_buffer;
	}

	return actual;
}

static int tmc_read_prepare_byte_cntr(struct tmc_drvdata *etr_drvdata)
{
	struct coresight_device *ctcu = tmc_etr_get_ctcu_device(etr_drvdata);
	struct ctcu_byte_cntr *byte_cntr_data;
	int ret = 0, powered;

	byte_cntr_data = ctcu_get_byte_cntr(ctcu, etr_drvdata->csdev);
	if (!byte_cntr_data)
		return -EINVAL;

	/*
	 * A generic read session is in progress, don't mark byte-cntr as
	 * reading even temporarily as it misleads the reader of that session.
	 */
	if (READ_ONCE(etr_drvdata->reading))
		return -EBUSY;

	scoped_guard(raw_spinlock_irqsave, &byte_cntr_data->spin_lock) {
		/*
		 * A byte-cntr read session is in progress. Check it before the
		 * sink mode, so that the generic read can't be used in the
		 * middle of the session either, while its etr_buf_list is not
		 * set up or cleaned yet.
		 */
		if (byte_cntr_data->reading)
			return -EBUSY;

		/* byte-cntr is operating with SYSFS mode being enabled only */
		if (coresight_get_mode(etr_drvdata->csdev) != CS_MODE_SYSFS)
			return -EINVAL;

		/*
		 * irq_enabled can only be changed with the lock held and reading
		 * cleared, so check it here to keep it stable once reading is set.
		 */
		if (!byte_cntr_data->irq_enabled)
			return -EINVAL;

		/* byte_cntr_data->enable may race with ctcu_platform_remove() */
		if (!byte_cntr_data->enable)
			return -ENODEV;

		/*
		 * Pin the module for the whole read session, so that rmmod
		 * fails instead of blocking in ctcu_platform_remove() until the
		 * file is closed.
		 */
		if (!try_module_get(THIS_MODULE))
			return -ENODEV;

		reinit_completion(&byte_cntr_data->session_done);
		byte_cntr_data->reading = true;
	}

	/* Setup an available etr_buf_list for byte-cntr */
	ret = tmc_create_etr_buf_list(etr_drvdata, 2);
	if (ret) {
		/*
		 * The path keeps the CTCU powered while byte-cntr is enabled,
		 * unless a generic read kept the sink enabled when the path was
		 * disabled. Get the power state out of the raw spinlock, it
		 * takes a spinlock_t.
		 */
		powered = pm_runtime_get_if_active(byte_cntr_data->ctcu_drvdata->dev);

		/*
		 * reading was set before the sleeping allocations, so
		 * ctcu_platform_remove() may be waiting for the session to end.
		 * Complete the session with reading cleared in one critical
		 * section, so that a new session can't start in between.
		 */
		scoped_guard(raw_spinlock_irqsave, &byte_cntr_data->spin_lock) {
			/*
			 * The byte-cntr can't serve the trace, e.g. the buffer
			 * is of the reserved mode, and the generic read is used
			 * instead. Stop the byte-cntr now, otherwise
			 * ctcu_byte_cntr_stop() skips it if the path is
			 * disabled with the generic read still open.
			 */
			if (ret == -EINVAL && byte_cntr_data->enable) {
				if (powered > 0)
					ctcu_cfg_byte_cntr_reg(byte_cntr_data->ctcu_drvdata,
							       0, byte_cntr_data->irq_ctrl_offset);
				byte_cntr_data->enable = false;
			}
			byte_cntr_data->reading = false;
			complete_all(&byte_cntr_data->session_done);
		}

		if (powered > 0)
			pm_runtime_put(byte_cntr_data->ctcu_drvdata->dev);
		module_put(THIS_MODULE);
		return ret;
	}

	/*
	 * The byte-cntr register is configured and the interrupts are counted
	 * since the path was enabled, so irq_cnt is not reset here.
	 */
	scoped_guard(raw_spinlock_irqsave, &byte_cntr_data->spin_lock)
		byte_cntr_data->buf_node = NULL;
	/*
	 * enable_irq_wake() may sleep on slow-bus irqchips, call it unlocked.
	 * It fails if the irqchip can't wake up the system, which only means the
	 * IRQ isn't a wakeup source, so don't fail the open but don't disable
	 * it on the close then.
	 */
	byte_cntr_data->irq_wake = !enable_irq_wake(byte_cntr_data->irq);

	return 0;
}

static int tmc_read_unprepare_byte_cntr(struct tmc_drvdata *etr_drvdata)
{
	struct coresight_device *ctcu = tmc_etr_get_ctcu_device(etr_drvdata);
	struct ctcu_byte_cntr *byte_cntr_data;

	/*
	 * Do the unprepare operation only when the byte_cntr_data->reading
	 * is truly set
	 */
	byte_cntr_data = ctcu_get_byte_cntr(ctcu, etr_drvdata->csdev);
	if (!byte_cntr_data || !byte_cntr_data->irq_enabled ||
	    !byte_cntr_data->reading)
		return -EINVAL;

	/*
	 * Drop the buf_node before the list is freed, as a reader which enters
	 * while reading is still set must not use the freed node.
	 */
	scoped_guard(raw_spinlock_irqsave, &byte_cntr_data->spin_lock)
		byte_cntr_data->buf_node = NULL;

	tmc_clean_etr_buf_list(etr_drvdata);

	/* disable_irq_wake() may sleep on slow-bus irqchips, call it unlocked */
	if (byte_cntr_data->irq_wake) {
		disable_irq_wake(byte_cntr_data->irq);
		byte_cntr_data->irq_wake = false;
	}

	/*
	 * The byte-cntr register is not accessed here: the trace path, which
	 * keeps the CTCU powered, may have been released already. It is reset
	 * when the path is disabled.
	 */
	scoped_guard(raw_spinlock_irqsave, &byte_cntr_data->spin_lock) {
		byte_cntr_data->reading = false;
		/*
		 * Complete the session with reading cleared in one critical
		 * section, so that a new session can't start in between.
		 * ctcu_platform_remove() may free byte_cntr_data after this,
		 * don't use it anymore.
		 */
		complete_all(&byte_cntr_data->session_done);
	}

	module_put(THIS_MODULE);

	return 0;
}

static const struct tmc_sysfs_ops byte_cntr_sysfs_ops = {
	.read_prepare	= tmc_read_prepare_byte_cntr,
	.read_unprepare	= tmc_read_unprepare_byte_cntr,
	.get_trace_data	= tmc_byte_cntr_get_data,
	.owner		= THIS_MODULE,
};

/* Start the byte-cntr function when the path is enabled. */
void ctcu_byte_cntr_start(struct coresight_device *csdev, struct coresight_path *path)
{
	struct coresight_device *sink = coresight_get_sink(path);
	struct tmc_drvdata *etr_drvdata;
	struct ctcu_byte_cntr *byte_cntr_data;
	enum etr_mode etr_mode;
	unsigned long size;

	byte_cntr_data = ctcu_get_byte_cntr(csdev, sink);
	if (!byte_cntr_data)
		return;

	etr_drvdata = dev_get_drvdata(sink->dev.parent);
	guard(raw_spinlock_irqsave)(&byte_cntr_data->spin_lock);
	/*
	 * Don't start byte-cntr function when irq_enabled is not set, or when
	 * the CTCU device is being removed. A byte-cntr read session of the
	 * previous trace doesn't matter: while its etr_buf_list exists the sink
	 * can't be enabled, and ctcu_byte_cntr_stop() stops the byte-cntr when
	 * the enabling of the path fails. Once the list is cleaned the session
	 * is ending, and the new trace must have the byte-cntr started for its
	 * own read session.
	 */
	if (!byte_cntr_data->irq_enabled || byte_cntr_data->removing)
		return;

	/*
	 * The etr_bufs of the reserved mode share one memory region, and the
	 * CATU is only programmed with the etr_buf of the CATU mode when the
	 * path is enabled, so they can't be switched by byte-cntr.
	 */
	etr_mode = READ_ONCE(etr_drvdata->etr_mode);
	if (etr_mode == ETR_MODE_RESRV || etr_mode == ETR_MODE_CATU)
		return;

	/*
	 * Don't start byte-cntr if the sink is already in use, the sink is
	 * enabled after the CTCU helper. If it's enabled by another path, the
	 * byte-cntr is started or not with the first path, and
	 * ctcu_byte_cntr_stop() does the same check. The buffer_size may also
	 * have been changed since then while the etr_buf in use is not. If it's
	 * used by perf, the enabling of the sink fails.
	 */
	if (coresight_get_mode(sink) != CS_MODE_DISABLED)
		return;

	/*
	 * buffer_size can be written at any time, read it once. A small buffer
	 * would raise the interrupt too often, use the generic read then.
	 */
	size = READ_ONCE(etr_drvdata->size);
	if (size < BYTE_CNTR_MIN_BUF_SIZE)
		return;

	/* A new trace starts with an empty etr_buf */
	atomic_set(&byte_cntr_data->irq_cnt, 0);

	/*
	 * Configure the byte-cntr register to enable IRQ while the path is
	 * enabled, the CTCU is powered then. The configured size is 5% of the
	 * buffer_size.
	 */
	ctcu_cfg_byte_cntr_reg(byte_cntr_data->ctcu_drvdata, size / MAX_IRQ_CNT,
			       byte_cntr_data->irq_ctrl_offset);
	byte_cntr_data->enable = true;
}

/* Stop the byte-cntr function when the path is disabled. */
void ctcu_byte_cntr_stop(struct coresight_device *csdev, struct coresight_path *path)
{
	struct coresight_device *sink = coresight_get_sink(path);
	struct ctcu_byte_cntr *byte_cntr_data;

	/*
	 * byte-cntr is never started for a perf path, which is the only one
	 * with a handle. Its disable runs in the atomic context of perf, where
	 * the waitqueue can't be used.
	 */
	if (path->handle)
		return;

	if (coresight_get_mode(sink) == CS_MODE_SYSFS)
		return;

	byte_cntr_data = ctcu_get_byte_cntr(csdev, sink);
	if (!byte_cntr_data)
		return;

	scoped_guard(raw_spinlock_irqsave, &byte_cntr_data->spin_lock) {
		/*
		 * Configure the byte-cntr register to disable IRQ before the
		 * path is released, the CTCU is still powered.
		 */
		if (byte_cntr_data->enable)
			ctcu_cfg_byte_cntr_reg(byte_cntr_data->ctcu_drvdata, 0,
					       byte_cntr_data->irq_ctrl_offset);
		byte_cntr_data->enable = false;
	}

	/* Wake up the blocked reader, which exits the byte-cntr reading */
	wake_up(&byte_cntr_data->wq);
}

int ctcu_byte_cntr_init(struct device *dev, struct ctcu_drvdata *drvdata, int etr_num)
{
	struct ctcu_byte_cntr *byte_cntr_data;
	struct device_node *nd = dev->of_node;
	int irq_num, ret, i, irq_registered = 0;

	for (i = 0; i < etr_num; i++) {
		byte_cntr_data = &drvdata->byte_cntr_data[i];
		/*
		 * Initialize the lock and the waitqueue before requesting the
		 * IRQ, and for every port as ctcu_platform_remove() uses them
		 * even if the IRQ of the port is not registered.
		 */
		byte_cntr_data->ctcu_drvdata = drvdata;
		init_waitqueue_head(&byte_cntr_data->wq);
		raw_spin_lock_init(&byte_cntr_data->spin_lock);
		mutex_init(&byte_cntr_data->read_lock);
		init_completion(&byte_cntr_data->session_done);
		/* No read session in progress */
		complete_all(&byte_cntr_data->session_done);

		irq_num = of_irq_get(nd, i);
		if (irq_num == -EPROBE_DEFER)
			return irq_num;
		/* The interrupts are optional, byte-cntr isn't supported then */
		if (irq_num <= 0) {
			dev_dbg(dev, "No IRQ for port%d, byte-cntr disabled\n", i);
			continue;
		}

		ret = devm_request_irq(dev, irq_num, byte_cntr_handler, 0,
				       dev_name(dev), byte_cntr_data);
		if (ret) {
			dev_err(dev, "Failed to register IRQ for port%d\n", i);
			continue;
		}

		byte_cntr_data->irq = irq_num;
		irq_registered++;
	}

	if (!irq_registered)
		return 0;

	scoped_guard(mutex, &byte_cntr_ops_lock) {
		tmc_etr_set_byte_cntr_sysfs_ops(&byte_cntr_sysfs_ops);
		byte_cntr_ops_users++;
		drvdata->byte_cntr_ops_held = true;
	}

	/*
	 * Drop the ops user when the CTCU device is removed or probe fails. The
	 * action is called at once if it can't be added, so fail the probe then.
	 */
	return devm_add_action_or_reset(dev, ctcu_byte_cntr_put_ops_action, drvdata);
}
