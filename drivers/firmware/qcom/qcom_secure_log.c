// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/io.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

static int qcom_log_trace_enable(void);
static void qcom_log_trace_disable(void);

#define CREATE_TRACE_POINTS
#include "qcom_secure_log.h"

#define QCOM_LOG_POLL_MS	50
/* Leave room for tracing headers on the smallest supported page size. */
#define QCOM_LOG_MAX_LINE_LEN	SZ_2K
#define QCOM_QSEE_LOG_SIZE	SZ_32K
#define QCOM_QSEE_LOG_SIZE_V2	SZ_128K

#define QCOM_SCM_FEAT_DIAG_ID		0x06
#define QCOM_SCM_SECURE_LOG_ENCRYPTED	BIT(0)
#define QCOM_SCM_SECURE_LOG_PLAIN_TEXT	BIT(1)

/* Prefix of the diagnostic header; offsets are relative to its start. */
struct qcom_tz_diag_header {
	__le32 magic;
	__le32 version;
	__le32 cpu_count;
	__le32 vmid_off;
	__le32 boot_off;
	__le32 reset_off;
	__le32 interrupt_off;
	__le32 ring_off;
	__le32 ring_len;
};

struct qcom_log_position_legacy {
	__le16 wrap;
	__le16 offset;
};

struct qcom_log_position {
	__le32 wrap;
	__le32 offset;
};

/* Native-width cursor; legacy values are widened when reading the producer. */
struct qcom_log_cursor {
	u32 wrap;
	u32 offset;
};

enum qcom_log_source {
	QCOM_LOG_TZ,
	QCOM_LOG_QSEE,
};

struct qcom_log_ring {
	enum qcom_log_source source;
	struct device *dev;
	struct list_head node;
	struct delayed_work work;
	u32 ring_len;
	struct qcom_log_cursor consumer;
	char *line;
	size_t line_len;
	bool discard_line;
	bool enlarged;
};

struct qcom_tz_log {
	struct qcom_log_ring ring;
	void __iomem *base;
	u32 ring_off;
};

struct qcom_qsee_log {
	struct qcom_log_ring ring;
	void *buf;
};

struct qcom_secure_log {
	struct qcom_tz_log tz;
	struct qcom_qsee_log *qsee;
};

static LIST_HEAD(qcom_secure_logs);
static DEFINE_MUTEX(qcom_secure_logs_lock);
static bool qcom_log_trace_active;
static struct device *qcom_qsee_log_dev;

static int qcom_log_trace_enable(void)
{
	struct qcom_log_ring *log;

	mutex_lock(&qcom_secure_logs_lock);
	WRITE_ONCE(qcom_log_trace_active, true);
	list_for_each_entry(log, &qcom_secure_logs, node)
		if (enable_delayed_work(&log->work))
			schedule_delayed_work(&log->work, 0);
	mutex_unlock(&qcom_secure_logs_lock);
	return 0;
}

static void qcom_log_trace_disable(void)
{
	struct qcom_log_ring *log;

	mutex_lock(&qcom_secure_logs_lock);
	WRITE_ONCE(qcom_log_trace_active, false);
	list_for_each_entry(log, &qcom_secure_logs, node)
		disable_delayed_work_sync(&log->work);
	mutex_unlock(&qcom_secure_logs_lock);
}

static int qcom_secure_log_get_layout(struct device *dev, bool *enlarged)
{
	u64 version;
	u32 major, minor;
	int ret;

	ret = qcom_scm_get_feat_version(QCOM_SCM_FEAT_DIAG_ID, &version);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot query TZ diagnostic feature version\n");

	major = FIELD_GET(GENMASK_ULL(31, 22), version);
	minor = FIELD_GET(GENMASK_ULL(21, 12), version);
	/* Diagnostic feature versions 9.2, 9.3 and 9.4 use 32-bit positions. */
	*enlarged = major == 9 && (minor == 2 || minor == 3 || minor == 4);
	return 0;
}

static size_t qcom_log_position_size(const struct qcom_log_ring *log)
{
	return log->enlarged ? sizeof(struct qcom_log_position) :
			       sizeof(struct qcom_log_position_legacy);
}

static bool qcom_log_read_position(struct qcom_log_ring *log,
				   struct qcom_log_cursor *pos)
{
	union {
		struct qcom_log_position_legacy legacy;
		struct qcom_log_position wide;
	} state;

	if (log->source == QCOM_LOG_TZ) {
		const struct qcom_tz_log *tz = container_of(log, struct qcom_tz_log, ring);
		size_t size = qcom_log_position_size(log);

		memcpy_fromio(&state, tz->base + tz->ring_off - size, size);
	} else {
		const struct qcom_qsee_log *qsee = container_of(log, struct qcom_qsee_log, ring);

		if (log->enlarged) {
			const struct qcom_log_position *producer = qsee->buf;

			state.wide.wrap = READ_ONCE(producer->wrap);
			state.wide.offset = READ_ONCE(producer->offset);
		} else {
			const struct qcom_log_position_legacy *producer = qsee->buf;

			state.legacy.wrap = READ_ONCE(producer->wrap);
			state.legacy.offset = READ_ONCE(producer->offset);
		}
	}

	if (log->enlarged) {
		pos->wrap = le32_to_cpu(state.wide.wrap);
		pos->offset = le32_to_cpu(state.wide.offset);
	} else {
		pos->wrap = le16_to_cpu(state.legacy.wrap);
		pos->offset = le16_to_cpu(state.legacy.offset);
	}

	/* Read ring data only after sampling the producer. */
	rmb();
	return pos->offset < log->ring_len;
}

static void qcom_log_emit_char(struct qcom_log_ring *log, char c)
{
	if (c == '\n') {
		if (!log->discard_line && log->line_len) {
			log->line[log->line_len] = '\0';
			trace_qcom_log(log->source == QCOM_LOG_QSEE ? "QSEE" : "TZ", log->line);
		}
		log->line_len = 0;
		log->discard_line = false;
	} else if (c && c != '\r' && !log->discard_line) {
		if (log->line_len == QCOM_LOG_MAX_LINE_LEN) {
			log->line_len = 0;
			log->discard_line = true;
			dev_warn_ratelimited(log->dev, "Discarding overlong %s log line\n",
					     log->source == QCOM_LOG_QSEE ? "QSEE" : "TZ");
		} else {
			log->line[log->line_len++] = c;
		}
	}
}

static void qcom_log_copy(struct qcom_log_ring *log, void *dst, u32 offset, u32 len)
{
	if (log->source == QCOM_LOG_QSEE) {
		struct qcom_qsee_log *qsee = container_of(log, struct qcom_qsee_log, ring);

		memcpy(dst, qsee->buf + qcom_log_position_size(log) + offset, len);
	} else {
		struct qcom_tz_log *tz = container_of(log, struct qcom_tz_log, ring);

		memcpy_fromio(dst, tz->base + tz->ring_off + offset, len);
	}
}

static u64 qcom_log_position_distance(const struct qcom_log_ring *log,
				      const struct qcom_log_cursor *newer,
				      const struct qcom_log_cursor *older)
{
	u32 wrap_mask = log->enlarged ? U32_MAX : U16_MAX;
	u32 wraps = (newer->wrap - older->wrap) & wrap_mask;

	return (u64)wraps * log->ring_len + newer->offset - older->offset;
}

/* Copy unread data and retain bytes not overtaken by the sampled producer. */
static void qcom_log_read_log(struct qcom_log_ring *log,
			      const struct qcom_log_cursor *producer)
{
	struct qcom_log_cursor *consumer = &log->consumer;
	struct qcom_log_cursor after;
	const char *source = log->source == QCOM_LOG_QSEE ? "QSEE" : "TZ";
	u64 available, advanced;
	u32 start = consumer->offset, count, first, i, skipped = 0;
	bool overwritten;
	char *data;

	if (producer->wrap == consumer->wrap && producer->offset < start)
		return;
	available = qcom_log_position_distance(log, producer, consumer);
	overwritten = available > log->ring_len;
	count = min_t(u64, available, log->ring_len);
	if (overwritten) {
		start = producer->offset;
		dev_warn_ratelimited(log->dev, "%s ring overrun; discarding incomplete records\n",
				     source);
	}
	if (!count)
		return;

	data = kvmalloc(count, GFP_KERNEL);
	if (!data)
		return;
	first = min(count, log->ring_len - start);
	qcom_log_copy(log, data, start, first);
	if (count > first)
		qcom_log_copy(log, data + first, 0, count - first);
	/* Finish the copy before re-reading producer metadata. */
	rmb();
	/* Keep only the suffix not overtaken by intervening firmware writes. */
	if (!qcom_log_read_position(log, &after) ||
	    (after.wrap == producer->wrap && after.offset < producer->offset))
		goto out;
	advanced = qcom_log_position_distance(log, &after, producer);
	if (advanced > log->ring_len - count) {
		skipped = min_t(u64, count, advanced - (log->ring_len - count));
		if (!overwritten)
			dev_warn_ratelimited(log->dev,
					     "%s ring overrun; discarding incomplete records\n",
					     source);
		overwritten = true;
		if (skipped == count)
			goto out;
	}

	if (overwritten) {
		log->line_len = 0;
		log->discard_line = true;
	}

	for (i = skipped; i < count; i++)
		qcom_log_emit_char(log, data[i]);
	*consumer = *producer;
out:
	kvfree(data);
}

static void qcom_log_collect(struct work_struct *work)
{
	struct qcom_log_ring *log = container_of(to_delayed_work(work),
						 struct qcom_log_ring, work);
	struct qcom_log_cursor producer;

	if (!READ_ONCE(qcom_log_trace_active))
		return;
	if (!trace_qcom_log_enabled())
		goto out;
	if (!qcom_log_read_position(log, &producer))
		goto out;

	qcom_log_read_log(log, &producer);
out:
	/* Trace-disable prevents the worker from rearming. */
	if (READ_ONCE(qcom_log_trace_active))
		schedule_delayed_work(&log->work, msecs_to_jiffies(QCOM_LOG_POLL_MS));
}

/*
 * Accept only a successful full-status query with plaintext enabled and
 * encryption disabled. Query errors do not permit logging.
 * If full status is unsupported, the legacy query only diagnoses encryption;
 * it cannot establish plaintext access, even when encryption is disabled.
 */
static int qcom_secure_log_query_status(struct device *dev)
{
	u64 encrypted;
	u32 status;
	int ret;

	ret = qcom_scm_query_secure_log_status(&status);
	if (!ret) {
		if (!(status & QCOM_SCM_SECURE_LOG_PLAIN_TEXT) ||
		    status & QCOM_SCM_SECURE_LOG_ENCRYPTED)
			return dev_err_probe(dev, -EOPNOTSUPP,
					     "Only unencrypted secure logs are supported\n");
		return 0;
	}
	if (ret != -EOPNOTSUPP)
		return dev_err_probe(dev, ret, "Cannot query secure log status\n");

	ret = qcom_scm_query_encrypted_log_feature(&encrypted);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot query secure log encryption\n");
	/* The legacy query cannot confirm plaintext buffer access. */
	return dev_err_probe(dev, -EOPNOTSUPP,
			     encrypted ? "Encrypted secure logs are unsupported\n" :
			     "Legacy log query cannot verify plaintext buffer access\n");
}

static int qcom_secure_log_tz_init(struct platform_device *pdev, struct qcom_tz_log *tz,
				   bool enlarged)
{
	struct qcom_log_ring *log = &tz->ring;
	struct device *dev = &pdev->dev;
	phys_addr_t phys, end;
	struct resource *res;
	void __iomem *slot;
	u32 diag_size;
	u64 addr;
	int ret;

	ret = of_property_read_u32(dev->of_node, "qcom,tz-log-size", &diag_size);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot read qcom,tz-log-size\n");

	log->dev = dev;
	log->enlarged = enlarged;
	if (diag_size < sizeof(struct qcom_tz_diag_header) + qcom_log_position_size(log) + 2)
		return dev_err_probe(dev, -EINVAL, "TZ diagnostic buffer is too small\n");

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) != sizeof(u64) ||
	    !IS_ALIGNED(res->start, sizeof(u64)))
		return -EINVAL;
	/* IMEM is shared with the parent SRAM driver. */
	slot = devm_ioremap(dev, res->start, sizeof(u64));
	if (!slot)
		return -ENOMEM;
	addr = readq(slot);
	phys = addr;
	if (!phys || phys != addr || !IS_ALIGNED(phys, sizeof(u32)) ||
	    check_add_overflow(phys, (phys_addr_t)diag_size - 1, &end))
		return -EINVAL;

	tz->base = devm_ioremap(dev, phys, diag_size);
	if (!tz->base)
		return -ENOMEM;
	tz->ring_off = readl(tz->base + offsetof(struct qcom_tz_diag_header, ring_off));
	log->ring_len = readl(tz->base + offsetof(struct qcom_tz_diag_header, ring_len));
	if (tz->ring_off < sizeof(struct qcom_tz_diag_header) + qcom_log_position_size(log) ||
	    log->ring_len < 2 ||
	    range_overflows_t(size_t, tz->ring_off, log->ring_len, diag_size))
		return dev_err_probe(dev, -EINVAL, "Invalid TZ diagnostic ring bounds\n");
	log->line = devm_kmalloc(dev, QCOM_LOG_MAX_LINE_LEN + 1, GFP_KERNEL);
	if (!log->line)
		return -ENOMEM;
	return 0;
}

static int qcom_secure_log_qsee_init(struct device *dev, struct qcom_secure_log *log,
				     bool enlarged)
{
	size_t size = enlarged ? QCOM_QSEE_LOG_SIZE_V2 : QCOM_QSEE_LOG_SIZE;
	size_t alloc_size = PAGE_ALIGN(size);
	struct qcom_qsee_log *qsee;
	dma_addr_t dma;
	u64 bridge = 0;
	int ret;

	/* The supported TZ log devices use identity DMA ranges. */
	if (device_iommu_mapped(dev))
		return -EOPNOTSUPP;

	guard(mutex)(&qcom_secure_logs_lock);
	if (qcom_qsee_log_dev)
		return -EBUSY;

	qsee = devm_kzalloc(dev, sizeof(*qsee), GFP_KERNEL);
	if (!qsee)
		return -ENOMEM;
	qsee->ring.line = devm_kmalloc(dev, QCOM_LOG_MAX_LINE_LEN + 1, GFP_KERNEL);
	if (!qsee->ring.line) {
		ret = -ENOMEM;
		goto free_qsee;
	}

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		goto free_line;
	qsee->buf = dma_alloc_coherent(dev, alloc_size, &dma, GFP_KERNEL);
	if (!qsee->buf) {
		ret = -ENOMEM;
		goto free_line;
	}

	if (!dma || !IS_ALIGNED(dma, PAGE_SIZE) || dma > U32_MAX - (alloc_size - 1)) {
		ret = -ERANGE;
		goto free_buf;
	}

	memset(qsee->buf, 0, alloc_size);
	dma_wmb();
	ret = qcom_tzmem_shm_bridge_create(dma, alloc_size, &bridge);
	if (ret)
		goto free_buf;
	if (!try_module_get(THIS_MODULE)) {
		ret = -ENODEV;
		goto delete_bridge;
	}
	ret = qcom_scm_register_qsee_log_buf(dma, size);
	if (ret) {
		module_put(THIS_MODULE);
		goto delete_bridge;
	}

	/* Keep the buffer, bridge and references while firmware may access it. */
	qcom_qsee_log_dev = get_device(dev);
	qsee->ring.dev = dev;
	qsee->ring.enlarged = enlarged;
	qsee->ring.source = QCOM_LOG_QSEE;
	qsee->ring.ring_len = size - qcom_log_position_size(&qsee->ring);
	log->qsee = qsee;

	return 0;

delete_bridge:
	qcom_tzmem_shm_bridge_delete(bridge);
free_buf:
	dma_free_coherent(dev, alloc_size, qsee->buf, dma);
free_line:
	devm_kfree(dev, qsee->ring.line);
free_qsee:
	devm_kfree(dev, qsee);
	return ret;
}

static void qcom_log_add(struct qcom_log_ring *log)
{
	INIT_DELAYED_WORK(&log->work, qcom_log_collect);
	list_add_tail(&log->node, &qcom_secure_logs);
	if (qcom_log_trace_active)
		schedule_delayed_work(&log->work, 0);
	else
		disable_delayed_work(&log->work);
}

static int qcom_secure_log_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcom_secure_log *log;
	bool enlarged;
	int ret;

	if (!qcom_scm_is_available())
		return dev_err_probe(dev, -EPROBE_DEFER, "SCM is not ready\n");
	log = devm_kzalloc(dev, sizeof(*log), GFP_KERNEL);
	if (!log)
		return -ENOMEM;
	ret = qcom_secure_log_query_status(dev);
	if (ret)
		return ret;
	ret = qcom_secure_log_get_layout(dev, &enlarged);
	if (ret)
		return ret;
	ret = qcom_secure_log_tz_init(pdev, &log->tz, enlarged);
	if (ret)
		return ret;

	ret = qcom_secure_log_qsee_init(dev, log, enlarged);
	if (ret && ret != -EOPNOTSUPP)
		dev_warn(dev, "QSEE log registration unavailable: %d\n", ret);

	platform_set_drvdata(pdev, log);
	mutex_lock(&qcom_secure_logs_lock);
	qcom_log_add(&log->tz.ring);
	if (log->qsee)
		qcom_log_add(&log->qsee->ring);
	mutex_unlock(&qcom_secure_logs_lock);
	return 0;
}

static void qcom_secure_log_remove(struct platform_device *pdev)
{
	struct qcom_secure_log *log = platform_get_drvdata(pdev);

	mutex_lock(&qcom_secure_logs_lock);
	list_del(&log->tz.ring.node);
	disable_delayed_work_sync(&log->tz.ring.work);
	if (log->qsee) {
		list_del(&log->qsee->ring.node);
		disable_delayed_work_sync(&log->qsee->ring.work);
	}
	mutex_unlock(&qcom_secure_logs_lock);
}

static const struct of_device_id qcom_secure_log_of_match[] = {
	{ .compatible = "qcom,tz-log" },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_secure_log_of_match);

static struct platform_driver qcom_secure_log_driver = {
	.probe = qcom_secure_log_probe,
	.remove = qcom_secure_log_remove,
	.driver = {
		.name = "qcom_secure_log",
		.of_match_table = qcom_secure_log_of_match,
	},
};
module_platform_driver(qcom_secure_log_driver);

MODULE_DESCRIPTION("Qualcomm Secure log tracing");
MODULE_LICENSE("GPL");
