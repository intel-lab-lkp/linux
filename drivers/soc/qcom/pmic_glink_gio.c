// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/atomic.h>
#include <linux/auxiliary_bus.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/soc/qcom/pdr.h>
#include <linux/soc/qcom/pmic_glink.h>
#include <linux/soc/qcom/pmic_gio.h>
#include <linux/soc/qcom/pmic_gio_regs.h>
#include <linux/spinlock.h>
#include <linux/stddef.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#define PMIC_GLINK_SEND_TIMEOUT		(5 * HZ)

/* GIO (Generic I/O) pmic_glink transaction opcode and mask */
#define GIO_OPCODE_BLOCK_READ		0x90
#define GIO_OPCODE_BLOCK_WRITE		0x91
#define GIO_OPCODE_ALERT_IND		0x92
#define GIO_OPCODE_MASK			GENMASK(15, 0)

#define GIO_RW_BUFFER_SIZE		1024
#define GIO_ALERT_MAX_PENDING		32

struct gio_alert_hdr {
	u8	revision;
	u8	reserved_1;
	__le16	serial_no;
} __packed;

struct gio_alert_info {
	u8	peripheral_id;
	u8	reserved_1;
	u8	alert_id;
	u8	reserved_2;
} __packed;

struct gio_alert_data {
	struct gio_alert_hdr	hdr;
	struct gio_alert_info	info;
	u8			payload[PMIC_GIO_ALERT_PAYLOAD_SIZE];
} __packed;

struct gio_alert_msg {
	struct pmic_glink_hdr	hdr;
	__le32			reserved;
	struct gio_alert_data	alt_data;
} __packed;

struct gio_read_req {
	struct pmic_glink_hdr	hdr;
	__le32			reserved;
	__le32			offset;
	__le32			length;
} __packed;

struct gio_read_resp {
	struct pmic_glink_hdr	hdr;
	u8			data[GIO_RW_BUFFER_SIZE];
	__le32			ret_code;
} __packed;

struct gio_write_req {
	struct pmic_glink_hdr	hdr;
	__le32			reserved;
	__le32			offset;
	__le32			length;
	u8			data[GIO_RW_BUFFER_SIZE];
} __packed;

struct gio_write_resp {
	struct pmic_glink_hdr	hdr;
	__le32			ret_code;
} __packed;

struct gio_alert_work {
	struct work_struct	work;
	struct pmic_glink_gio	*pgio;
	u8			peripheral_id;
	u8			alert_id;
	u8			payload[PMIC_GIO_ALERT_PAYLOAD_SIZE];
};

struct pmic_glink_gio {
	struct device *dev;

	struct pmic_glink_client *client;
	struct pmic_gio_device *gio;

	struct workqueue_struct *wq;
	struct work_struct init_work;
	struct completion ack;
	atomic_t alert_pending;

	struct mutex consumer_lock;	/* serializes consumer creation against removal */
	spinlock_t lock;	/* protects the transaction state and flags */
	bool pending;
	u16 pending_opcode;
	int ack_error;
	unsigned int buf_size;
	u8 *buf;
	bool removing;
	bool service_up;

	struct gio_write_req write_req;

	struct auxiliary_device *rtc_aux;
};

/* Must be called with pgio->lock held. */
static void pmic_glink_gio_reset_transaction(struct pmic_glink_gio *pgio)
{
	pgio->pending = false;
	pgio->pending_opcode = 0;
	pgio->ack_error = 0;
	pgio->buf = NULL;
	pgio->buf_size = 0;
}

/* Must be called with pgio->lock held. */
static void pmic_glink_gio_complete_transaction(struct pmic_glink_gio *pgio)
{
	pgio->pending = false;
	pgio->pending_opcode = 0;
	pgio->buf = NULL;
	pgio->buf_size = 0;
	complete(&pgio->ack);
}

static int pmic_glink_gio_prepare_transaction(struct pmic_glink_gio *pgio, u16 opcode,
					      void *buf, size_t buf_size)
{
	guard(spinlock_irqsave)(&pgio->lock);

	if (pgio->removing)
		return -ENODEV;

	if (!pgio->service_up)
		return -ENETRESET;

	reinit_completion(&pgio->ack);
	pgio->pending = true;
	pgio->pending_opcode = opcode;
	pgio->ack_error = 0;
	pgio->buf = buf;
	pgio->buf_size = buf_size;

	return 0;
}

static int pmic_glink_gio_wait_ack(struct pmic_glink_gio *pgio)
{
	bool timed_out;
	int ret;

	timed_out = !wait_for_completion_timeout(&pgio->ack, PMIC_GLINK_SEND_TIMEOUT);

	scoped_guard(spinlock_irqsave, &pgio->lock) {
		/*
		 * The response may have been handled after the wait timed out
		 * but before the lock was taken; in that case the transaction
		 * is already complete and its result is valid.
		 */
		timed_out = timed_out && pgio->pending;
		ret = pgio->ack_error;
		pmic_glink_gio_reset_transaction(pgio);
	}

	/*
	 * If a BLOCK_READ/BLOCK_WRITE request times out, its response may still
	 * arrive later and be mistaken for a newer request with the same opcode:
	 * neither gio_read_resp nor gio_write_resp carries any offset/length/
	 * sequence identifier, so a late response cannot be distinguished from
	 * the response to whichever transaction is pending when it arrives.
	 * Fixing this would need a per-transaction generation counter/sequence
	 * number threaded through the request and checked against the response
	 * before trusting it. However, this has not been implemented at the
	 * firmware side, so just print an error message and abort the current
	 * request instead.
	 *
	 * The same limitation applies when remove() or a PDR down notification
	 * aborts a transaction: the request is sent after the transaction is
	 * prepared and the lock is dropped, so an abort landing in between
	 * fails the caller but cannot stop the request from being sent, and
	 * the send cannot be made atomic with the abort as it may sleep.
	 * - On remove(), nothing consumes the stale response afterwards.
	 * - On PDR down, the request normally goes nowhere as the remote
	 *   service is going away. Only if the service is back up before the
	 *   send does firmware execute the aborted request, and its response,
	 *   which carries no identifier, may then be mistaken for the response
	 *   to the next pending transaction with the same opcode. This is
	 *   considered unlikely and cannot be fixed without firmware support.
	 */
	if (timed_out) {
		dev_err(pgio->dev,
			"GIO transaction timed out, response may still be in flight\n");
		return -ETIMEDOUT;
	}

	return ret;
}

static int pmic_glink_gio_read(struct pmic_gio_device *gio, unsigned int reg,
			       void *val, size_t val_size)
{
	struct pmic_glink_gio *pgio = gio->drvdata;
	struct gio_read_req req = {};
	int ret;

	if (!val || !val_size)
		return -EINVAL;

	if (val_size > GIO_RW_BUFFER_SIZE) {
		dev_err(pgio->dev, "Read length %zu exceeds maximum buffer size %d\n",
			val_size, GIO_RW_BUFFER_SIZE);
		return -EINVAL;
	}

	req.hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_GIO);
	req.hdr.type = cpu_to_le32(PMIC_GLINK_REQ_RESP);
	req.hdr.opcode = cpu_to_le32(GIO_OPCODE_BLOCK_READ);
	req.offset = cpu_to_le32(reg);
	req.length = cpu_to_le32(val_size);

	ret = pmic_glink_gio_prepare_transaction(pgio, GIO_OPCODE_BLOCK_READ, val, val_size);
	if (ret)
		return ret;

	ret = pmic_glink_send(pgio->client, &req, sizeof(req));
	if (ret) {
		dev_err(pgio->dev, "Failed to send GIO read request to 0x%05x: %d\n", reg, ret);

		scoped_guard(spinlock_irqsave, &pgio->lock) {
			pmic_glink_gio_reset_transaction(pgio);
		}

		return ret;
	}

	ret = pmic_glink_gio_wait_ack(pgio);
	if (ret)
		dev_err(pgio->dev, "GIO read from 0x%05x failed: %d\n", reg, ret);

	return ret;
}

static int pmic_glink_gio_write(struct pmic_gio_device *gio, unsigned int reg,
				const void *val, size_t val_size)
{
	struct pmic_glink_gio *pgio = gio->drvdata;
	struct gio_write_req *req = &pgio->write_req;
	int ret;

	if (!val || !val_size)
		return -EINVAL;

	if (val_size > GIO_RW_BUFFER_SIZE) {
		dev_err(pgio->dev, "Write length %zu exceeds maximum buffer size %d\n",
			val_size, GIO_RW_BUFFER_SIZE);
		return -EINVAL;
	}

	req->hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_GIO);
	req->hdr.type = cpu_to_le32(PMIC_GLINK_REQ_RESP);
	req->hdr.opcode = cpu_to_le32(GIO_OPCODE_BLOCK_WRITE);
	req->offset = cpu_to_le32(reg);
	req->length = cpu_to_le32(val_size);
	memcpy(req->data, val, val_size);

	ret = pmic_glink_gio_prepare_transaction(pgio, GIO_OPCODE_BLOCK_WRITE, NULL, 0);
	if (ret)
		return ret;

	ret = pmic_glink_send(pgio->client, req, offsetof(struct gio_write_req, data) + val_size);
	if (ret) {
		dev_err(pgio->dev, "Failed to send GIO write request to 0x%05x: %d\n", reg, ret);

		scoped_guard(spinlock_irqsave, &pgio->lock)
			pmic_glink_gio_reset_transaction(pgio);

		return ret;
	}

	ret = pmic_glink_gio_wait_ack(pgio);
	if (ret)
		dev_err(pgio->dev, "GIO write to 0x%05x failed: %d\n", reg, ret);

	return ret;
}

static const struct pmic_gio_device_ops pmic_glink_gio_ops = {
	.read = pmic_glink_gio_read,
	.write = pmic_glink_gio_write,
};

static void pmic_glink_gio_pdr_notify(void *priv, int state)
{
	struct pmic_glink_gio *pgio = priv;
	bool service_up;

	guard(spinlock_irqsave)(&pgio->lock);

	service_up = state == SERVREG_SERVICE_STATE_UP;

	if (pgio->removing)
		return;

	pgio->service_up = service_up;
	if (!service_up && pgio->pending) {
		pgio->ack_error = -ENETRESET;
		pmic_glink_gio_complete_transaction(pgio);
	}

	if (!service_up)
		pmic_gio_set_state(pgio->gio, PMIC_GIO_STATE_DOWN);
	else
		queue_work(pgio->wq, &pgio->init_work);
}

static void pmic_glink_gio_init_work(struct work_struct *work)
{
	struct pmic_glink_gio *pgio = container_of(work, struct pmic_glink_gio, init_work);
	struct auxiliary_device *aux;

	scoped_guard(spinlock_irqsave, &pgio->lock) {
		if (pgio->removing || !pgio->service_up)
			return;

		pmic_gio_set_state(pgio->gio, PMIC_GIO_STATE_UP);
	}

	/*
	 * Create GIO consumers after PDR to ensure the transport
	 * is up before consumers use the GIO regmap device. Hold
	 * consumer_lock and re-check @removing, which remove() sets
	 * under the same lock, so no consumer is created once the
	 * transport has been torn down.
	 *
	 * Known limitations:
	 *
	 * - remove() takes consumer_lock before it sets @removing and aborts
	 *   the pending transaction, so it waits for a consumer probe already
	 *   in progress, and that probe cannot be aborted in the meantime. If
	 *   the transport is removed without a PDR down notification while
	 *   the probe has a GIO access outstanding, the firmware never
	 *   answers and the access only fails after PMIC_GLINK_SEND_TIMEOUT,
	 *   which delays remove() by the same amount (more if the probe makes
	 *   several accesses). Nothing else is affected, the removal just
	 *   stalls.
	 *
	 *   This could be avoided by setting @removing and aborting the
	 *   transaction under pgio->lock before taking consumer_lock. That
	 *   would, however, allow a consumer probe that already passed the
	 *   @removing check to run while remove() marks the transport DOWN,
	 *   so the consumer could be created with the transport down. The
	 *   stall is accepted instead, as it needs remove() to race with the
	 *   consumer creation, which is rare, and it is harmless, whereas
	 *   creating a consumer after teardown has started is not.
	 *
	 * - A PDR down is not serialized against the consumer creation, as
	 *   pdr_notify() runs in atomic context and cannot wait for a probe.
	 *   This only matters when the service goes UP, which queues this
	 *   work, and goes DOWN again before the consumer probe is done, for
	 *   example when the remote processor crashes right after it came up.
	 *   The consumer is then probed with the transport down and its
	 *   initial GIO accesses fail with -ENETRESET (the pending one) or
	 *   -ENOTCONN. The consumer is kept, as @rtc_aux is already set, and
	 *   works once the service is back up. The race is considered rare
	 *   enough to accept. Consumers must handle the transport going down
	 *   at any time anyway, through the GIO state notifier.
	 */
	guard(mutex)(&pgio->consumer_lock);

	if (pgio->removing || pgio->rtc_aux)
		return;

	aux = devm_pmic_gio_add_consumer(pgio->gio, "rtc");
	if (IS_ERR(aux)) {
		dev_err(pgio->dev, "failed to add RTC consumer: %pe\n", aux);
		return;
	}

	pgio->rtc_aux = aux;
}

static void pmic_glink_gio_alert_work(struct work_struct *work)
{
	struct gio_alert_work *alert_work = container_of(work, struct gio_alert_work, work);

	pmic_gio_handle_alert(alert_work->pgio->gio, alert_work->peripheral_id,
			      alert_work->alert_id, alert_work->payload);
	atomic_dec(&alert_work->pgio->alert_pending);
	kfree(alert_work);
}

static void pmic_glink_gio_callback(const void *data, size_t len, void *priv)
{
	const struct pmic_glink_hdr *hdr = data;
	const struct gio_alert_msg *alert_msg;
	const struct gio_write_resp *tx_resp;
	const struct gio_read_resp *rx_resp;
	struct pmic_glink_gio *pgio = priv;
	size_t copy_size;
	u16 opcode;

	if (!data || len < sizeof(*hdr)) {
		dev_warn(pgio->dev, "Invalid packet received (len: %zu)\n", len);
		return;
	}

	opcode = FIELD_GET(GIO_OPCODE_MASK, le32_to_cpu(hdr->opcode));

	switch (opcode) {
	case GIO_OPCODE_BLOCK_READ:
		if (len != sizeof(struct gio_read_resp)) {
			dev_warn(pgio->dev, "Invalid read response message, length: %zu\n", len);
			return;
		}

		rx_resp = data;

		scoped_guard(spinlock_irqsave, &pgio->lock) {
			if (!pgio->pending || pgio->pending_opcode != GIO_OPCODE_BLOCK_READ) {
				dev_warn(pgio->dev, "Unexpected GIO read response, dropping\n");
				return;
			}

			if (le32_to_cpu(rx_resp->ret_code) != 0) {
				pgio->ack_error = -EREMOTEIO;
				dev_warn(pgio->dev, "GIO read response failed (%u)\n",
					 le32_to_cpu(rx_resp->ret_code));
			} else if (pgio->buf) {
				copy_size = min_t(size_t, pgio->buf_size, GIO_RW_BUFFER_SIZE);
				memcpy(pgio->buf, rx_resp->data, copy_size);
			}
			pmic_glink_gio_complete_transaction(pgio);
		}
		break;

	case GIO_OPCODE_BLOCK_WRITE:
		if (len != sizeof(struct gio_write_resp)) {
			dev_warn(pgio->dev, "Invalid write response message, length: %zu\n", len);
			return;
		}

		tx_resp = data;

		scoped_guard(spinlock_irqsave, &pgio->lock) {
			if (!pgio->pending || pgio->pending_opcode != GIO_OPCODE_BLOCK_WRITE) {
				dev_warn(pgio->dev, "Unexpected GIO write response, dropping\n");
				return;
			}

			if (le32_to_cpu(tx_resp->ret_code) != 0) {
				pgio->ack_error = -EREMOTEIO;
				dev_warn(pgio->dev, "GIO write response failed (%u)\n",
					 le32_to_cpu(tx_resp->ret_code));
			}
			pmic_glink_gio_complete_transaction(pgio);
		}
		break;

	case GIO_OPCODE_ALERT_IND: {
		if (len != sizeof(struct gio_alert_msg)) {
			dev_warn(pgio->dev, "Invalid alert message, length: %zu\n", len);
			return;
		}

		if (atomic_read(&pgio->alert_pending) >= GIO_ALERT_MAX_PENDING) {
			dev_warn_ratelimited(pgio->dev,
					     "Too many pending GIO alerts, dropping\n");
			return;
		}

		struct gio_alert_work *alert_work __free(kfree) =
				kmalloc_obj(*alert_work, GFP_ATOMIC);
		if (!alert_work)
			return;

		alert_msg = data;

		INIT_WORK(&alert_work->work, pmic_glink_gio_alert_work);
		alert_work->pgio = pgio;
		alert_work->peripheral_id = alert_msg->alt_data.info.peripheral_id;
		alert_work->alert_id = alert_msg->alt_data.info.alert_id;
		memcpy(alert_work->payload,
		       alert_msg->alt_data.payload,
		       PMIC_GIO_ALERT_PAYLOAD_SIZE);

		scoped_guard(spinlock_irqsave, &pgio->lock) {
			if (pgio->removing || !pgio->service_up)
				return;

			atomic_inc(&pgio->alert_pending);
			if (queue_work(pgio->wq, &alert_work->work))
				retain_and_null_ptr(alert_work);
			else
				atomic_dec(&pgio->alert_pending);
		}
		break;
	}
	default:
		break;
	}
}

static int pmic_glink_gio_probe(struct auxiliary_device *adev,
				const struct auxiliary_device_id *id)
{
	struct pmic_glink_gio *pgio;
	struct device *dev = &adev->dev;

	pgio = devm_kzalloc(dev, sizeof(*pgio), GFP_KERNEL);
	if (!pgio)
		return -ENOMEM;

	pgio->dev = dev;
	mutex_init(&pgio->consumer_lock);
	spin_lock_init(&pgio->lock);
	init_completion(&pgio->ack);
	INIT_WORK(&pgio->init_work, pmic_glink_gio_init_work);
	dev_set_drvdata(dev, pgio);

	pgio->client = devm_pmic_glink_client_alloc(dev, PMIC_GLINK_OWNER_GIO,
						    pmic_glink_gio_callback,
						    pmic_glink_gio_pdr_notify,
						    pgio);
	if (IS_ERR(pgio->client))
		return PTR_ERR(pgio->client);

	pgio->gio = devm_pmic_gio_register(dev, &pmic_glink_gio_ops, pgio);
	if (IS_ERR(pgio->gio))
		return dev_err_probe(dev, PTR_ERR(pgio->gio), "failed to register GIO device\n");

	pgio->wq = devm_alloc_ordered_workqueue(dev, "pmic_glink_gio", WQ_FREEZABLE);
	if (!pgio->wq)
		return -ENOMEM;

	pmic_glink_client_register(pgio->client);

	return 0;
}

static void pmic_glink_gio_remove(struct auxiliary_device *adev)
{
	struct pmic_glink_gio *pgio = dev_get_drvdata(&adev->dev);

	scoped_guard(mutex, &pgio->consumer_lock) {
		scoped_guard(spinlock_irqsave, &pgio->lock) {
			pgio->removing = true;
			pgio->service_up = false;
			if (pgio->pending) {
				pgio->ack_error = -ENODEV;
				pmic_glink_gio_complete_transaction(pgio);
			}
			pmic_gio_set_state(pgio->gio, PMIC_GIO_STATE_DOWN);
		}
	}

	cancel_work_sync(&pgio->init_work);
	flush_workqueue(pgio->wq);
}

static const struct auxiliary_device_id pmic_glink_gio_id_table[] = {
	{ .name = "pmic_glink.gio", },
	{},
};
MODULE_DEVICE_TABLE(auxiliary, pmic_glink_gio_id_table);

static struct auxiliary_driver pmic_glink_gio_driver = {
	.name = "pmic_glink_gio",
	.probe = pmic_glink_gio_probe,
	.remove = pmic_glink_gio_remove,
	.id_table = pmic_glink_gio_id_table,
};

module_auxiliary_driver(pmic_glink_gio_driver);

MODULE_DESCRIPTION("Qualcomm PMIC GLINK GIO driver");
MODULE_LICENSE("GPL");
