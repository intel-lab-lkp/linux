// SPDX-License-Identifier: GPL-2.0
/*
 * StarFive RERI (RISC-V RAS Error-record Register Interface) EDAC driver
 *
 * Copyright (C) 2024 StarFive Technology Co., Ltd.
 */

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/edac.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <linux/lockdep.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/types.h>

#include "edac_module.h"

#define RERI_VENDOR_IMPL_ID		0x0
#define RERI_VENDOR_ID			GENMASK_ULL(31, 0)
#define RERI_IMPL_ID			GENMASK_ULL(63, 32)

#define RERI_BANK_INFO			0x8
#define RERI_BANK_VERSION		GENMASK_ULL(63, 56)
#define RERI_BANK_LAYOUT		GENMASK_ULL(23, 22)
#define RERI_BANK_NUMBER_RECORD		GENMASK_ULL(21, 16)
#define RERI_BANK_INSTANCE_ID		GENMASK_ULL(15, 0)

#define RERI_VALID_SUMMARY		0x10
#define RERI_VALID_BITMAP		GENMASK_ULL(63, 1)
#define RERI_VALID_SV			BIT_ULL(0)

#define RERI_RECORD_OFFSET(x)		(0x40 + ((x) << 6))

#define RERI_RECORD_CONTROL(x)		RERI_RECORD_OFFSET(x)
#define RERI_CONTROL_CUSTOM		GENMASK_ULL(63, 60)
#define RERI_CONTROL_SRDP		BIT_ULL(49)
#define RERI_CONTROL_SINV		BIT_ULL(48)
#define RERI_CONTROL_EID		GENMASK_ULL(47, 32)
#define RERI_CONTROL_UECS		GENMASK_ULL(7, 6)
#define RERI_CONTROL_UEDS		GENMASK_ULL(5, 4)
#define RERI_CONTROL_CES		GENMASK_ULL(3, 2)
#define RERI_CONTROL_CECE		BIT_ULL(1)
#define RERI_CONTROL_ELSE		BIT_ULL(0)

#define RERI_EID_MAX			0xFFFF
#define RERI_SIGNAL_LOW			0x1
#define RERI_SIGNAL_HIGH		0x2

#define RERI_RECORD_STATUS(x)		(RERI_RECORD_OFFSET(x) + 0x08)
#define RERI_STATUS_CEC			GENMASK_ULL(63, 48)
#define RERI_STATUS_EC			GENMASK_ULL(31, 24)
#define RERI_STATUS_RDIP		BIT_ULL(23)
#define RERI_STATUS_CECO		BIT_ULL(21)
#define RERI_STATUS_SCRUB		BIT_ULL(20)
#define RERI_STATUS_TSV			BIT_ULL(17)
#define RERI_STATUS_SIV			BIT_ULL(16)
#define RERI_STATUS_AIT			GENMASK_ULL(15, 12)
#define RERI_STATUS_IV			BIT_ULL(11)
#define RERI_STATUS_TT			GENMASK_ULL(10, 8)
#define RERI_STATUS_C			BIT_ULL(7)
#define RERI_STATUS_MO			BIT_ULL(6)
#define RERI_STATUS_PRI			GENMASK_ULL(5, 4)
#define RERI_STATUS_UEC			BIT_ULL(3)
#define RERI_STATUS_UED			BIT_ULL(2)
#define RERI_STATUS_CE			BIT_ULL(1)
#define RERI_STATUS_V			BIT_ULL(0)

#define RERI_CEC_OVERFLOW		0x10000

/* Error codes 64 - 255 are designated for custom use */
#define RERI_EC_CUSTOM_BASE		0x40
#define RERI_EC_INJECT_CE		0x40
#define RERI_EC_INJECT_UED		0x41
#define RERI_EC_INJECT_UEC		0x42

#define RERI_RECORD_ADDR_INFO(x)	(RERI_RECORD_OFFSET(x) + 0x10)
#define RERI_RECORD_INFO(x)		(RERI_RECORD_OFFSET(x) + 0x18)
#define RERI_RECORD_SUPPL_INFO(x)	(RERI_RECORD_OFFSET(x) + 0x20)
#define RERI_RECORD_TIMESTAMP(x)	(RERI_RECORD_OFFSET(x) + 0x28)

/*
 * How many times a record is read again when hardware keeps overwriting it
 * while it is being read.
 */
#define RERI_MAX_READS			4

/* Software state of an error record */
struct starfive_reri_record {
	/* Value of the hardware CE counter that is already accounted for */
	u16 last_cec;
	/* The pending CE counter overflow is already accounted for */
	bool ceco_counted;
};

/* The registers that describe a logged error */
struct starfive_reri_error {
	u64 status;
	u64 addr_info;
	u64 info;
	u64 suppl_info;
};

struct starfive_reri_device {
	void __iomem *base;
	const char *bank_name;
	const char **record_name;
	struct starfive_reri_record *records;
	unsigned int total_record;
	struct edac_device_ctl_info *edac_dev;
	/* Serializes the access to the error records and the EDAC counters */
	spinlock_t lock;
};

static const char * const starfive_reri_ec_desc[] = {
	[0]  = "None",
	[1]  = "Other unspecified error",
	[2]  = "Corrupted data access error",
	[3]  = "Cache block data error",
	[4]  = "Cache scrubbing detected error",
	[5]  = "Cache address/control state error",
	[6]  = "Cache unspecified error",
	[7]  = "Snoop-filter/directory address/control state error",
	[8]  = "Snoop-filter/directory unspecified error",
	[9]  = "TLB/Page-walk cache data error",
	[10] = "TLB/Page-walk cache address/control state error",
	[11] = "TLB/Page-walk cache unspecified error",
	[12] = "Hart state error",
	[13] = "Interrupt controller state error",
	[14] = "Interconnect data error",
	[15] = "Interconnect other error",
	[16] = "Internal watchdog error",
	[17] = "Internal datapath, memory or execution error",
	[18] = "System memory command/address bus error",
	[19] = "System memory unspecified error",
	[20] = "System memory data error",
	[21] = "System Memory scrubbing detected error",
	[22] = "Protocol Error - illegal input/output error",
	[23] = "Protocol Error - illegal/unexpected state error",
	[24] = "Protocol Error - timeout error",
	[25] = "System internal controller error",
	[26] = "Deferred error pass-through not supported",
	[27] = "PCIe/CXL detected error",
	/* 28 - 63 are reserved for future standard use */
	[RERI_EC_INJECT_CE]  = "Manual Error Inject CE",
	[RERI_EC_INJECT_UED] = "Manual Error Inject UED",
	[RERI_EC_INJECT_UEC] = "Manual Error Inject UEC",
};

static const char *starfive_reri_error_encoding(u8 ec)
{
	if (ec < ARRAY_SIZE(starfive_reri_ec_desc) && starfive_reri_ec_desc[ec])
		return starfive_reri_ec_desc[ec];

	if (ec < RERI_EC_CUSTOM_BASE)
		return "Unspecified standard error";

	return "Unspecified custom error";
}

/* The information registers only hold defined values when flagged as valid */
static void starfive_reri_read_error(struct starfive_reri_device *reri,
				     unsigned int idx,
				     struct starfive_reri_error *err)
{
	err->status = readq(reri->base + RERI_RECORD_STATUS(idx));

	if (FIELD_GET(RERI_STATUS_AIT, err->status))
		err->addr_info = readq(reri->base + RERI_RECORD_ADDR_INFO(idx));

	if (err->status & RERI_STATUS_IV)
		err->info = readq(reri->base + RERI_RECORD_INFO(idx));

	if (err->status & RERI_STATUS_SIV)
		err->suppl_info = readq(reri->base + RERI_RECORD_SUPPL_INFO(idx));
}

static void starfive_reri_log_error_info(struct starfive_reri_device *reri,
					 unsigned int idx,
					 const struct starfive_reri_error *err)
{
	struct device *dev = reri->edac_dev->dev;
	const char *name = reri->record_name[idx];

	if (FIELD_GET(RERI_STATUS_AIT, err->status))
		dev_warn(dev, "%s: address/info type %llu: %#llx\n", name,
			 FIELD_GET(RERI_STATUS_AIT, err->status),
			 err->addr_info);

	if (err->status & RERI_STATUS_IV)
		dev_warn(dev, "%s: info: %#llx\n", name, err->info);

	if (err->status & RERI_STATUS_SIV)
		dev_warn(dev, "%s: supplemental info: %#llx\n", name,
			 err->suppl_info);
}

/*
 * Report and invalidate the error logged in a record and account for the
 * corrected errors counted by it.
 *
 * Returns true if there was anything to report.
 */
static bool starfive_reri_check_record(struct starfive_reri_device *reri,
				       unsigned int idx)
{
	void __iomem *control_reg = reri->base + RERI_RECORD_CONTROL(idx);
	void __iomem *status_reg = reri->base + RERI_RECORD_STATUS(idx);
	const char *ce_msg = "CE not logged in the error record";
	struct edac_device_ctl_info *edac_dev = reri->edac_dev;
	struct starfive_reri_record *record = &reri->records[idx];
	unsigned int ce_count, ue_count, i;
	struct starfive_reri_error err;
	u64 control, status;
	bool ce_logged = false;
	bool handled = false;
	const char *msg;
	u16 cec;

	lockdep_assert_held(&reri->lock);

	/* sinv and srdp always read as zero */
	control = readq(control_reg);
	status = readq(status_reg);

	for (i = 0; (status & RERI_STATUS_V) && i < RERI_MAX_READS; i++) {
		handled = true;

		/*
		 * Flag the read as being in progress. Hardware clears rdip
		 * again when it overwrites the record with a new error.
		 */
		writeq(control | RERI_CONTROL_SRDP, control_reg);
		starfive_reri_read_error(reri, idx, &err);

		/* The record is only invalidated while rdip is still set */
		writeq(control | RERI_CONTROL_SINV, control_reg);
		status = readq(status_reg);

		/* Overwritten while it was read, read the new error instead */
		if ((status & RERI_STATUS_V) && !(status & RERI_STATUS_RDIP))
			continue;

		starfive_reri_log_error_info(reri, idx, &err);

		/* ec describes the most severe error class that is logged */
		msg = starfive_reri_error_encoding(FIELD_GET(RERI_STATUS_EC,
							     err.status));
		if (err.status & (RERI_STATUS_UEC | RERI_STATUS_UED)) {
			/* mo: at least one more error of this class occurred */
			ue_count = err.status & RERI_STATUS_MO ? 2 : 1;
			edac_device_handle_ue_count(edac_dev, ue_count, 0, idx,
						    msg);
		} else if (err.status & RERI_STATUS_CE) {
			ce_logged = true;
			ce_msg = msg;
		}
	}

	/* cec keeps counting no matter what the record holds, it wraps around */
	cec = FIELD_GET(RERI_STATUS_CEC, status);
	ce_count = (u16)(cec - record->last_cec);
	record->last_cec = cec;

	if (!(status & RERI_STATUS_CECO)) {
		record->ceco_counted = false;
	} else {
		/* The counter went all the way around */
		if (!ce_count && !record->ceco_counted)
			ce_count = RERI_CEC_OVERFLOW;

		/*
		 * ceco is cleared by writing the status register. Hardware
		 * only accepts the write while the record is invalid, so a
		 * corrected error that is logged in between makes hardware
		 * drop the write instead of losing the new count.
		 */
		if (!(status & RERI_STATUS_V))
			writeq(status & ~RERI_STATUS_CECO, status_reg);

		record->ceco_counted = !!(readq(status_reg) & RERI_STATUS_CECO);
	}

	/* A logged CE that was not counted, e.g. an injected one */
	if (ce_logged && !ce_count)
		ce_count = 1;

	if (ce_count) {
		handled = true;
		edac_device_handle_ce_count(edac_dev, ce_count, 0, idx, ce_msg);
	}

	return handled;
}

static bool starfive_reri_check_records(struct starfive_reri_device *reri)
{
	bool handled = false;
	unsigned int i;

	guard(spinlock_irqsave)(&reri->lock);

	for (i = 0; i < reri->total_record; i++)
		handled |= starfive_reri_check_record(reri, i);

	return handled;
}

/*
 * Both RAS signals are handled alike: whichever handler runs first reports
 * every record that holds an error, regardless of its severity.
 */
static irqreturn_t starfive_reri_irq_handler(int irq, void *dev_id)
{
	return IRQ_RETVAL(starfive_reri_check_records(dev_id));
}

/*
 * With cece set a CE is only signalled when the CE counter overflows, poll
 * the records to report the corrected errors in time.
 */
static void starfive_reri_check(struct edac_device_ctl_info *edac_dev)
{
	starfive_reri_check_records(edac_dev->pvt_info);
}

static int starfive_reri_parse_dt(struct platform_device *pdev,
				  struct starfive_reri_device *reri)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	unsigned int nr_records;
	int count, ret;

	reri->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(reri->base))
		return PTR_ERR(reri->base);

	nr_records = FIELD_GET(RERI_BANK_NUMBER_RECORD,
			       readq(reri->base + RERI_BANK_INFO));

	ret = of_property_read_string(np, "label", &reri->bank_name);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read label\n");

	count = of_property_count_strings(np, "starfive,record-names");
	if (count < 0)
		return dev_err_probe(dev, count,
				     "failed to read starfive,record-names\n");

	if (count != nr_records)
		return dev_err_probe(dev, -EINVAL,
				     "%d record names for %u records\n",
				     count, nr_records);

	reri->record_name = devm_kcalloc(dev, count, sizeof(*reri->record_name),
					 GFP_KERNEL);
	reri->records = devm_kcalloc(dev, count, sizeof(*reri->records),
				     GFP_KERNEL);
	if (!reri->record_name || !reri->records)
		return -ENOMEM;

	ret = of_property_read_string_array(np, "starfive,record-names",
					    reri->record_name, count);
	if (ret < 0)
		return dev_err_probe(dev, ret,
				     "failed to read starfive,record-names\n");

	reri->total_record = count;

	return 0;
}

static ssize_t starfive_reri_block_name_show(struct kobject *kobj,
					     struct attribute *attr, char *data)
{
	struct edac_device_block *block =
		container_of(kobj, struct edac_device_block, kobj);
	struct starfive_reri_device *reri = block->instance->ctl->pvt_info;

	return sysfs_emit(data, "%s\n",
			  reri->record_name[block - block->instance->blocks]);
}

/* The attributes carry no per-block data, all blocks share them */
static struct edac_dev_sysfs_block_attribute starfive_reri_block_attrs[] = {
	{
		.attr = {
			.name = "name",
			.mode = 0444,
		},
		.show = starfive_reri_block_name_show,
	},
};

static int starfive_reri_inject(struct starfive_reri_device *reri, u64 idx,
				bool ue)
{
	void __iomem *control_reg, *status_reg;
	u64 control, status;

	if (idx >= reri->total_record)
		return -EINVAL;

	control_reg = reri->base + RERI_RECORD_CONTROL(idx);
	status_reg = reri->base + RERI_RECORD_STATUS(idx);

	guard(spinlock_irqsave)(&reri->lock);

	/* Report what the record holds, it must be invalid to be written */
	starfive_reri_check_record(reri, idx);

	/* Keep hardware from logging into the record while it is written */
	control = readq(control_reg);
	writeq(control & ~RERI_CONTROL_ELSE, control_reg);

	status = readq(status_reg);
	if (status & RERI_STATUS_V) {
		writeq(control, control_reg);
		return -EBUSY;
	}

	/* Keep the CE counter and describe the error to inject */
	status &= RERI_STATUS_CEC | RERI_STATUS_CECO;
	if (ue)
		status |= RERI_STATUS_UEC |
			  FIELD_PREP(RERI_STATUS_EC, RERI_EC_INJECT_UEC);
	else
		status |= RERI_STATUS_CE |
			  FIELD_PREP(RERI_STATUS_EC, RERI_EC_INJECT_CE);
	writeq(status, status_reg);

	/*
	 * The record becomes valid once eid has counted down to zero. An UE
	 * is then signalled, a CE is picked up by the next poll.
	 */
	control &= ~RERI_CONTROL_EID;
	control |= FIELD_PREP(RERI_CONTROL_EID, RERI_EID_MAX);
	writeq(control, control_reg);

	return 0;
}

static int starfive_reri_inject_ce_set(void *data, u64 val)
{
	return starfive_reri_inject(data, val, false);
}
DEFINE_SIMPLE_ATTRIBUTE(starfive_reri_inject_ce_fops, NULL,
			starfive_reri_inject_ce_set, "%llu\n");

static int starfive_reri_inject_ue_set(void *data, u64 val)
{
	return starfive_reri_inject(data, val, true);
}
DEFINE_SIMPLE_ATTRIBUTE(starfive_reri_inject_ue_fops, NULL,
			starfive_reri_inject_ue_set, "%llu\n");

static void starfive_reri_debugfs_remove(void *data)
{
	edac_debugfs_remove_recursive(data);
}

/* Writing a record number to the files injects an error into that record */
static int starfive_reri_debugfs_init(struct starfive_reri_device *reri,
				      const char *name)
{
	struct dentry *dir;

	if (!IS_ENABLED(CONFIG_EDAC_DEBUG))
		return 0;

	dir = edac_debugfs_create_dir(name);
	edac_debugfs_create_file("inject_ce", 0200, dir, reri,
				 &starfive_reri_inject_ce_fops);
	edac_debugfs_create_file("inject_ue", 0200, dir, reri,
				 &starfive_reri_inject_ue_fops);

	return devm_add_action_or_reset(reri->edac_dev->dev,
					starfive_reri_debugfs_remove, dir);
}

/* Route UEC to the high and CE counter overflows to the low priority signal */
static void starfive_reri_enable_signals(struct starfive_reri_device *reri)
{
	unsigned int i;
	u64 control;

	guard(spinlock_irqsave)(&reri->lock);

	for (i = 0; i < reri->total_record; i++) {
		control = readq(reri->base + RERI_RECORD_CONTROL(i));
		control &= ~(RERI_CONTROL_UECS | RERI_CONTROL_UEDS |
			     RERI_CONTROL_CES | RERI_CONTROL_EID);
		control |= FIELD_PREP(RERI_CONTROL_UECS, RERI_SIGNAL_HIGH) |
			   FIELD_PREP(RERI_CONTROL_CES, RERI_SIGNAL_LOW) |
			   RERI_CONTROL_CECE | RERI_CONTROL_ELSE;
		writeq(control, reri->base + RERI_RECORD_CONTROL(i));
	}
}

/* Errors are still logged and are reported when the driver is bound again */
static void starfive_reri_disable_signals(void *data)
{
	struct starfive_reri_device *reri = data;
	unsigned int i;
	u64 control;

	guard(spinlock_irqsave)(&reri->lock);

	for (i = 0; i < reri->total_record; i++) {
		control = readq(reri->base + RERI_RECORD_CONTROL(i));
		control &= ~(RERI_CONTROL_UECS | RERI_CONTROL_UEDS |
			     RERI_CONTROL_CES | RERI_CONTROL_EID);
		writeq(control, reri->base + RERI_RECORD_CONTROL(i));
	}
}

static void starfive_reri_free_ctl_info(void *data)
{
	edac_device_free_ctl_info(data);
}

static void starfive_reri_del_device(void *data)
{
	edac_device_del_device(data);
}

static int starfive_reri_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct edac_device_ctl_info *edac_dev;
	char edac_name[EDAC_DEVICE_NAME_LEN];
	struct starfive_reri_device *reri;
	struct edac_device_block *block;
	const char *hi_name, *lo_name;
	int high_irq, low_irq, ret;
	unsigned int i;

	reri = devm_kzalloc(dev, sizeof(*reri), GFP_KERNEL);
	if (!reri)
		return -ENOMEM;

	spin_lock_init(&reri->lock);

	ret = starfive_reri_parse_dt(pdev, reri);
	if (ret)
		return ret;

	high_irq = platform_get_irq_byname(pdev, "hp");
	if (high_irq < 0)
		return high_irq;

	low_irq = platform_get_irq_byname(pdev, "lp");
	if (low_irq < 0)
		return low_irq;

	hi_name = devm_kasprintf(dev, GFP_KERNEL, "%s-hi", dev_name(dev));
	lo_name = devm_kasprintf(dev, GFP_KERNEL, "%s-lo", dev_name(dev));
	if (!hi_name || !lo_name)
		return -ENOMEM;

	/* The EDAC core would silently truncate a longer name */
	if (snprintf(edac_name, sizeof(edac_name), "reri-%s",
		     reri->bank_name) >= sizeof(edac_name))
		return dev_err_probe(dev, -EINVAL, "label \"%s\" is too long\n",
				     reri->bank_name);

	/* The EDAC core only copies the names, it does not modify them */
	edac_dev = edac_device_alloc_ctl_info(0, edac_name, 1,
					      (char *)reri->bank_name,
					      reri->total_record, 0,
					      edac_device_alloc_index());
	if (!edac_dev)
		return -ENOMEM;

	/*
	 * Registered before the interrupts are requested, so that it is
	 * released after the interrupt handlers are gone.
	 */
	ret = devm_add_action_or_reset(dev, starfive_reri_free_ctl_info,
				       edac_dev);
	if (ret)
		return ret;

	for (i = 0; i < reri->total_record; i++) {
		block = &edac_dev->blocks[i];
		block->block_attributes = starfive_reri_block_attrs;
		block->nr_attribs = ARRAY_SIZE(starfive_reri_block_attrs);
	}

	/* Everything the interrupt handlers use must be set up from here on */
	reri->edac_dev = edac_dev;
	edac_dev->pvt_info = reri;
	edac_dev->dev = dev;
	edac_dev->mod_name = dev->driver->name;
	edac_dev->ctl_name = dev->driver->name;
	edac_dev->dev_name = dev_name(dev);
	edac_dev->edac_check = starfive_reri_check;

	ret = devm_request_irq(dev, high_irq, starfive_reri_irq_handler, 0,
			       hi_name, reri);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request hp interrupt\n");

	ret = devm_request_irq(dev, low_irq, starfive_reri_irq_handler, 0,
			       lo_name, reri);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request lp interrupt\n");

	/* edac_device_add_device() does not return an errno */
	if (edac_device_add_device(edac_dev))
		return dev_err_probe(dev, -ENXIO, "failed to register EDAC device\n");

	ret = devm_add_action_or_reset(dev, starfive_reri_del_device, dev);
	if (ret)
		return ret;

	starfive_reri_enable_signals(reri);

	ret = devm_add_action_or_reset(dev, starfive_reri_disable_signals,
				       reri);
	if (ret)
		return ret;

	return starfive_reri_debugfs_init(reri, edac_name);
}

static const struct of_device_id starfive_reri_of_match[] = {
	{ .compatible = "starfive,jhb100-reri" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, starfive_reri_of_match);

static struct platform_driver starfive_reri_driver = {
	.probe = starfive_reri_probe,
	.driver = {
		.name = "starfive-reri",
		.of_match_table = starfive_reri_of_match,
	},
};
module_platform_driver(starfive_reri_driver);

MODULE_DESCRIPTION("StarFive RERI EDAC driver");
MODULE_AUTHOR("Lianfeng Ouyang <lianfeng.ouyang@starfivetech.com>");
MODULE_LICENSE("GPL");
