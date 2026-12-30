// SPDX-License-Identifier: GPL-2.0
/*
 * RISC-V RAS Error-record Register Interface (RERI) EDAC driver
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
#include <linux/wordpart.h>

#include "edac_module.h"

#define RERI_BANK_INFO			0x8
#define RERI_BANK_VERSION		GENMASK_ULL(63, 56)
#define RERI_BANK_VERSION_1		0x1
#define RERI_BANK_LAYOUT		GENMASK_ULL(23, 22)
#define RERI_BANK_NUMBER_RECORD		GENMASK_ULL(21, 16)

#define RERI_RECORD_OFFSET(x)		(0x40 + ((x) << 6))

#define RERI_RECORD_CONTROL(x)		RERI_RECORD_OFFSET(x)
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
#define RERI_STATUS_SIV			BIT_ULL(16)
#define RERI_STATUS_AIT			GENMASK_ULL(15, 12)
#define RERI_STATUS_IV			BIT_ULL(11)
#define RERI_STATUS_MO			BIT_ULL(6)
#define RERI_STATUS_UEC			BIT_ULL(3)
#define RERI_STATUS_UED			BIT_ULL(2)
#define RERI_STATUS_CE			BIT_ULL(1)
#define RERI_STATUS_V			BIT_ULL(0)

#define RERI_CEC_OVERFLOW		0x10000

/*
 * Error codes 64 - 255 are designated for custom use. The driver uses two
 * of them for the errors it injects.
 */
#define RERI_EC_CUSTOM_BASE		0x40
#define RERI_EC_INJECT_CE		0x40
#define RERI_EC_INJECT_UEC		0x42

#define RERI_RECORD_ADDR_INFO(x)	(RERI_RECORD_OFFSET(x) + 0x10)
#define RERI_RECORD_INFO(x)		(RERI_RECORD_OFFSET(x) + 0x18)
#define RERI_RECORD_SUPPL_INFO(x)	(RERI_RECORD_OFFSET(x) + 0x20)

/*
 * How many times a record is read again when hardware keeps overwriting it
 * while it is being read.
 */
#define RERI_MAX_READS			4

/* Software state of an error record */
struct riscv_reri_record {
	/* Value of the hardware CE counter that is already accounted for */
	u16 last_cec;
	/* The pending CE counter overflow is already accounted for */
	bool ceco_counted;
	/* An error was injected and not reported yet */
	bool injected;
	/* The CEs that the record still holds are already counted from cec */
	bool logged_ce_counted;
};

/* The registers that describe a logged error */
struct riscv_reri_error {
	u64 status;
	u64 addr_info;
	u64 info;
	u64 suppl_info;
};

struct riscv_reri_device {
	void __iomem *base;
	const char **record_name;
	struct riscv_reri_record *records;
	unsigned int total_record;
	struct edac_device_ctl_info *edac_dev;
	/* Serializes the access to the error records and the EDAC counters */
	spinlock_t lock;
};

static const char * const riscv_reri_ec_desc[] = {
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
};

static const char *riscv_reri_error_encoding(u8 ec, bool injected)
{
	/*
	 * The vendor of the error bank defines what the custom error codes
	 * mean, the driver only knows the ones of the errors it injected.
	 */
	if (injected && ec == RERI_EC_INJECT_CE)
		return "Manual Error Inject CE";

	if (injected && ec == RERI_EC_INJECT_UEC)
		return "Manual Error Inject UEC";

	if (ec < ARRAY_SIZE(riscv_reri_ec_desc) && riscv_reri_ec_desc[ec])
		return riscv_reri_ec_desc[ec];

	if (ec < RERI_EC_CUSTOM_BASE)
		return "Unspecified standard error";

	return "Unspecified custom error";
}

/*
 * RERI only guarantees that 4-byte accesses are single-copy atomic, an 8-byte
 * access may be split into two of them. cec is in the upper and ceco in the
 * lower half of the status register, they only belong together if cec did not
 * wrap around between reading the two halves. If it did, it is far from
 * wrapping around again, so reading both halves once more is enough.
 *
 * The upper half is the older one: a CE that is logged in between shows up as
 * a valid record that cec does not count yet, and never the other way round.
 */
static u64 riscv_reri_read_status(struct riscv_reri_device *reri,
				  unsigned int idx)
{
	void __iomem *reg = reri->base + RERI_RECORD_STATUS(idx);
	u32 lo, hi, next;

	hi = readl(reg + 4);
	lo = readl(reg);
	next = readl(reg + 4);
	if (next < hi) {
		hi = next;
		lo = readl(reg);
	}

	return (u64)hi << 32 | lo;
}

/* The information registers only hold defined values when flagged as valid */
static void riscv_reri_read_error(struct riscv_reri_device *reri,
				  unsigned int idx,
				  struct riscv_reri_error *err)
{
	err->status = riscv_reri_read_status(reri, idx);

	if (FIELD_GET(RERI_STATUS_AIT, err->status))
		err->addr_info = readq(reri->base + RERI_RECORD_ADDR_INFO(idx));

	if (err->status & RERI_STATUS_IV)
		err->info = readq(reri->base + RERI_RECORD_INFO(idx));

	if (err->status & RERI_STATUS_SIV)
		err->suppl_info = readq(reri->base + RERI_RECORD_SUPPL_INFO(idx));
}

static void riscv_reri_log_error_info(struct riscv_reri_device *reri,
				      unsigned int idx,
				      const struct riscv_reri_error *err)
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
static bool riscv_reri_check_record(struct riscv_reri_device *reri,
				    unsigned int idx)
{
	void __iomem *control_reg = reri->base + RERI_RECORD_CONTROL(idx);
	void __iomem *status_reg = reri->base + RERI_RECORD_STATUS(idx);
	const char *ce_msg = "CE not logged in the error record";
	struct edac_device_ctl_info *edac_dev = reri->edac_dev;
	struct riscv_reri_record *record = &reri->records[idx];
	unsigned int ce_count, ue_count, ce_logged = 0, i;
	struct riscv_reri_error err;
	u64 control = 0, status, recheck;
	bool handled = false;
	const char *msg;
	u16 cec;
	u8 ec;

	lockdep_assert_held(&reri->lock);

	status = riscv_reri_read_status(reri, idx);

	/*
	 * sinv and srdp always read as zero. eid is left out, writing it back
	 * would start an error injection again. If the record is valid while
	 * the injection still counts down, it holds an error that hardware
	 * detected, and writing control below stops the injection.
	 */
	if (status & RERI_STATUS_V) {
		control = readq(control_reg);
		if (control & RERI_CONTROL_EID)
			record->injected = false;
		control &= ~RERI_CONTROL_EID;
	}

	for (i = 0; (status & RERI_STATUS_V) && i < RERI_MAX_READS; i++) {
		handled = true;

		/*
		 * Flag the read as being in progress. Hardware clears rdip
		 * again when a new error updates the record.
		 */
		writeq(control | RERI_CONTROL_SRDP, control_reg);
		riscv_reri_read_error(reri, idx, &err);

		/*
		 * Updated while it was read, read it again. It may now hold an
		 * error that hardware detected, so do not decode it as an
		 * injected one any more.
		 */
		status = riscv_reri_read_status(reri, idx);
		if (!(status & RERI_STATUS_RDIP)) {
			record->injected = false;
			continue;
		}

		/*
		 * Hardware does not invalidate the record if a new error has
		 * updated it since, the next iteration reads that error.
		 */
		writeq(control | RERI_CONTROL_SINV, control_reg);
		status = riscv_reri_read_status(reri, idx);

		riscv_reri_log_error_info(reri, idx, &err);

		/* ec describes the most severe error class that is logged */
		ec = FIELD_GET(RERI_STATUS_EC, err.status);
		msg = riscv_reri_error_encoding(ec, record->injected);
		record->injected = false;
		if (err.status & (RERI_STATUS_UEC | RERI_STATUS_UED)) {
			/*
			 * uec and ued are sticky, both are set if errors of both
			 * classes occurred. mo: at least one more error of the
			 * most severe class occurred.
			 */
			ue_count = !!(err.status & RERI_STATUS_UEC) +
				   !!(err.status & RERI_STATUS_UED) +
				   !!(err.status & RERI_STATUS_MO);
			edac_device_handle_ue_count(edac_dev, ue_count, 0, idx,
						    msg);
		} else if (err.status & RERI_STATUS_CE) {
			ce_msg = msg;
		}

		/* ce is sticky as well, but mo only covers the CEs of a CE record */
		if ((err.status & RERI_STATUS_CE) && !record->logged_ce_counted) {
			ce_logged++;
			if (!(err.status & (RERI_STATUS_UEC | RERI_STATUS_UED)) &&
			    (err.status & RERI_STATUS_MO))
				ce_logged++;
		}
	}

	/* cec keeps counting no matter what the record holds, it wraps around */
	cec = FIELD_GET(RERI_STATUS_CEC, status);
	ce_count = (u16)(cec - record->last_cec);

	if (!(status & RERI_STATUS_CECO)) {
		record->ceco_counted = false;
	} else {
		/* ceco asserts the signal configured in ces */
		handled = true;

		/*
		 * The counter wrapped around. Unless it ended up below its
		 * last value, the difference does not show the wrap.
		 */
		if (!record->ceco_counted && cec >= record->last_cec)
			ce_count += RERI_CEC_OVERFLOW;

		/*
		 * ceco is cleared by writing the status register. Hardware
		 * only accepts the write while the record is invalid, so a
		 * corrected error that is logged in between makes hardware
		 * drop the write instead of losing the new count. Only write
		 * the lower half, cec is in the upper one and may have changed.
		 */
		if (!(status & RERI_STATUS_V))
			writel(lower_32_bits(status & ~RERI_STATUS_CECO),
			       status_reg);

		/*
		 * ceco is still set if hardware dropped the write. It is also
		 * set if cec wrapped around again since status was read, that
		 * overflow is not accounted for yet.
		 */
		recheck = riscv_reri_read_status(reri, idx);
		record->ceco_counted = (recheck & RERI_STATUS_CECO) &&
				       FIELD_GET(RERI_STATUS_CEC, recheck) >= cec;
	}

	record->last_cec = cec;

	/*
	 * The record is still valid if hardware kept updating it while it was
	 * read. Its error is reported by a later check, but if cec counts the
	 * corrected errors, a CE is already counted now.
	 */
	if (!(status & RERI_STATUS_V))
		record->logged_ce_counted = false;
	else if (ce_count)
		record->logged_ce_counted = true;

	/* Logged CEs that cec did not count: injected, or cec not implemented */
	if (!ce_count)
		ce_count = ce_logged;

	if (ce_count) {
		handled = true;
		edac_device_handle_ce_count(edac_dev, ce_count, 0, idx, ce_msg);
	}

	return handled;
}

static bool riscv_reri_check_records(struct riscv_reri_device *reri)
{
	bool handled = false;
	unsigned int i;

	/* Do not keep interrupts disabled for the whole bank */
	for (i = 0; i < reri->total_record; i++) {
		guard(spinlock_irqsave)(&reri->lock);
		handled |= riscv_reri_check_record(reri, i);
	}

	return handled;
}

/*
 * Both RAS signals are handled alike: whichever handler runs first reports
 * every record that holds an error, regardless of its severity.
 */
static irqreturn_t riscv_reri_irq_handler(int irq, void *dev_id)
{
	return IRQ_RETVAL(riscv_reri_check_records(dev_id));
}

/*
 * With cece set a CE is only signalled when the CE counter overflows, poll
 * the records to report the corrected errors in time. The poll also reports
 * the errors of a bank whose RAS signals are not wired to interrupts.
 */
static void riscv_reri_check(struct edac_device_ctl_info *edac_dev)
{
	riscv_reri_check_records(edac_dev->pvt_info);
}

/* Returns the number of records of the bank, which must have a name each */
static int riscv_reri_count_records(struct device *dev, void __iomem *base)
{
	unsigned int nr_records;
	u64 bank_info;
	int count;

	/* The layout of the registers depends on version and layout */
	bank_info = readq(base + RERI_BANK_INFO);
	if (FIELD_GET(RERI_BANK_VERSION, bank_info) != RERI_BANK_VERSION_1 ||
	    FIELD_GET(RERI_BANK_LAYOUT, bank_info))
		return dev_err_probe(dev, -ENODEV,
				     "unsupported register layout: version %llu layout %llu\n",
				     FIELD_GET(RERI_BANK_VERSION, bank_info),
				     FIELD_GET(RERI_BANK_LAYOUT, bank_info));

	nr_records = FIELD_GET(RERI_BANK_NUMBER_RECORD, bank_info);

	count = of_property_count_strings(dev->of_node, "riscv,record-names");
	if (count < 0)
		return dev_err_probe(dev, count,
				     "failed to read riscv,record-names\n");

	if (count != nr_records)
		return dev_err_probe(dev, -EINVAL,
				     "%d record names for %u records\n",
				     count, nr_records);

	return count;
}

static int riscv_reri_init_records(struct device *dev,
				   struct riscv_reri_device *reri,
				   unsigned int count)
{
	unsigned int i;
	u64 status;
	int ret;

	reri->record_name = devm_kcalloc(dev, count, sizeof(*reri->record_name),
					 GFP_KERNEL);
	reri->records = devm_kcalloc(dev, count, sizeof(*reri->records),
				     GFP_KERNEL);
	if (!reri->record_name || !reri->records)
		return -ENOMEM;

	ret = of_property_read_string_array(dev->of_node, "riscv,record-names",
					    reri->record_name, count);
	if (ret < 0)
		return dev_err_probe(dev, ret,
				     "failed to read riscv,record-names\n");

	/*
	 * The CE counters keep counting while the driver is not bound and
	 * across a reboot. Start from their current values, so that the
	 * corrected errors that were already reported are not reported again.
	 */
	for (i = 0; i < count; i++) {
		status = riscv_reri_read_status(reri, i);
		reri->records[i].last_cec = FIELD_GET(RERI_STATUS_CEC, status);
		reri->records[i].ceco_counted = !!(status & RERI_STATUS_CECO);
	}

	reri->total_record = count;

	return 0;
}

static ssize_t riscv_reri_block_name_show(struct kobject *kobj,
					  struct attribute *attr, char *data)
{
	struct edac_device_block *block =
		container_of(kobj, struct edac_device_block, kobj);
	struct riscv_reri_device *reri = block->instance->ctl->pvt_info;

	return sysfs_emit(data, "%s\n",
			  reri->record_name[block - block->instance->blocks]);
}

/* The attributes carry no per-block data, all blocks share them */
static struct edac_dev_sysfs_block_attribute riscv_reri_block_attrs[] = {
	{
		.attr = {
			.name = "name",
			.mode = 0444,
		},
		.show = riscv_reri_block_name_show,
	},
};

static int riscv_reri_inject(struct riscv_reri_device *reri, u64 idx, bool ue)
{
	void __iomem *control_reg, *status_reg;
	u64 control, status;
	bool armed;

	if (idx >= reri->total_record)
		return -EINVAL;

	control_reg = reri->base + RERI_RECORD_CONTROL(idx);
	status_reg = reri->base + RERI_RECORD_STATUS(idx);

	guard(spinlock_irqsave)(&reri->lock);

	/* Report what the record holds, it must be invalid to be written */
	riscv_reri_check_record(reri, idx);

	/*
	 * Keep hardware from logging into the record while it is written. eid
	 * keeps counting down: if the record is valid now, the next check needs
	 * it to tell an injected error from one that hardware detected.
	 */
	control = readq(control_reg) & ~RERI_CONTROL_EID;
	writel(lower_32_bits(control & ~RERI_CONTROL_ELSE), control_reg);

	status = riscv_reri_read_status(reri, idx);
	if (!(status & RERI_STATUS_V)) {
		/* Stop an earlier injection, unless it completes just now */
		writel(upper_32_bits(control), control_reg + 4);
		status = riscv_reri_read_status(reri, idx);
	}
	if (status & RERI_STATUS_V) {
		writel(lower_32_bits(control), control_reg);
		return -EBUSY;
	}

	/*
	 * Describe the error to inject. Keep ceco, and leave cec in the upper
	 * half alone.
	 */
	status &= RERI_STATUS_CECO;
	if (ue)
		status |= RERI_STATUS_UEC |
			  FIELD_PREP(RERI_STATUS_EC, RERI_EC_INJECT_UEC);
	else
		status |= RERI_STATUS_CE |
			  FIELD_PREP(RERI_STATUS_EC, RERI_EC_INJECT_CE);
	writel(lower_32_bits(status), status_reg);

	/*
	 * The record becomes valid once eid has counted down to zero. An UE
	 * is then signalled, a CE is picked up by the next poll. eid is
	 * hardwired to zero if the record does not support error injection.
	 * Read it before the status, it may have counted down already.
	 */
	writel(upper_32_bits(control | FIELD_PREP(RERI_CONTROL_EID, RERI_EID_MAX)),
	       control_reg + 4);
	armed = readl(control_reg + 4) & upper_32_bits(RERI_CONTROL_EID);
	if (!armed)
		armed = riscv_reri_read_status(reri, idx) & RERI_STATUS_V;
	reri->records[idx].injected = armed;

	/* Only let hardware log errors again after the injection is set up */
	writel(lower_32_bits(control), control_reg);

	return armed ? 0 : -EOPNOTSUPP;
}

static int riscv_reri_inject_ce_set(void *data, u64 val)
{
	return riscv_reri_inject(data, val, false);
}
DEFINE_SIMPLE_ATTRIBUTE(riscv_reri_inject_ce_fops, NULL,
			riscv_reri_inject_ce_set, "%llu\n");

static int riscv_reri_inject_ue_set(void *data, u64 val)
{
	return riscv_reri_inject(data, val, true);
}
DEFINE_SIMPLE_ATTRIBUTE(riscv_reri_inject_ue_fops, NULL,
			riscv_reri_inject_ue_set, "%llu\n");

static void riscv_reri_debugfs_remove(void *data)
{
	edac_debugfs_remove_recursive(data);
}

/* Writing a record number to the files injects an error into that record */
static int riscv_reri_debugfs_init(struct riscv_reri_device *reri,
				   const char *name)
{
	struct dentry *dir;

	if (!IS_ENABLED(CONFIG_EDAC_DEBUG))
		return 0;

	dir = edac_debugfs_create_dir(name);
	edac_debugfs_create_file("inject_ce", 0200, dir, reri,
				 &riscv_reri_inject_ce_fops);
	edac_debugfs_create_file("inject_ue", 0200, dir, reri,
				 &riscv_reri_inject_ue_fops);

	return devm_add_action_or_reset(reri->edac_dev->dev,
					riscv_reri_debugfs_remove, dir);
}

/*
 * Route UEC to the high and CE counter overflows to the low priority signal,
 * if the signal is wired to an interrupt. Without it the poll reports them.
 */
static void riscv_reri_enable_signals(struct riscv_reri_device *reri,
				      bool high, bool low)
{
	u64 control, signals;
	unsigned int i;

	signals = RERI_CONTROL_CECE | RERI_CONTROL_ELSE;
	if (high)
		signals |= FIELD_PREP(RERI_CONTROL_UECS, RERI_SIGNAL_HIGH);
	if (low)
		signals |= FIELD_PREP(RERI_CONTROL_CES, RERI_SIGNAL_LOW);

	guard(spinlock_irqsave)(&reri->lock);

	for (i = 0; i < reri->total_record; i++) {
		control = readq(reri->base + RERI_RECORD_CONTROL(i));
		control &= ~(RERI_CONTROL_UECS | RERI_CONTROL_UEDS |
			     RERI_CONTROL_CES | RERI_CONTROL_EID);
		writeq(control | signals, reri->base + RERI_RECORD_CONTROL(i));
	}
}

/* A logged error is reported when the driver is bound again */
static void riscv_reri_disable_signals(void *data)
{
	struct riscv_reri_device *reri = data;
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

static void riscv_reri_free_ctl_info(void *data)
{
	edac_device_free_ctl_info(data);
}

static void riscv_reri_del_device(void *data)
{
	edac_device_del_device(data);
}

static int riscv_reri_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct edac_device_ctl_info *edac_dev;
	char edac_name[EDAC_DEVICE_NAME_LEN];
	struct riscv_reri_device *reri;
	struct edac_device_block *block;
	const char *hi_name, *lo_name, *bank_name;
	int high_irq, low_irq, count, ret;
	void __iomem *base;
	unsigned int i;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	ret = of_property_read_string(dev->of_node, "label", &bank_name);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read label\n");

	count = riscv_reri_count_records(dev, base);
	if (count < 0)
		return count;

	/* RERI does not tell how the RAS signals are wired, both are optional */
	high_irq = platform_get_irq_byname_optional(pdev, "hp");
	if (high_irq < 0 && high_irq != -ENXIO)
		return high_irq;

	low_irq = platform_get_irq_byname_optional(pdev, "lp");
	if (low_irq < 0 && low_irq != -ENXIO)
		return low_irq;

	hi_name = devm_kasprintf(dev, GFP_KERNEL, "%s-hi", dev_name(dev));
	lo_name = devm_kasprintf(dev, GFP_KERNEL, "%s-lo", dev_name(dev));
	if (!hi_name || !lo_name)
		return -ENOMEM;

	/* The EDAC core would silently truncate a longer name */
	if (snprintf(edac_name, sizeof(edac_name), "reri-%s",
		     bank_name) >= sizeof(edac_name))
		return dev_err_probe(dev, -EINVAL, "label \"%s\" is too long\n",
				     bank_name);

	/*
	 * The EDAC core allocates reri as private data and frees it with the
	 * EDAC device. It only copies the names, it does not modify them.
	 */
	edac_dev = edac_device_alloc_ctl_info(sizeof(*reri), edac_name, 1,
					      (char *)bank_name, count, 0,
					      edac_device_alloc_index());
	if (!edac_dev)
		return -ENOMEM;

	/*
	 * Registered before the interrupts are requested, so that it is
	 * released after the interrupt handlers are gone.
	 */
	ret = devm_add_action_or_reset(dev, riscv_reri_free_ctl_info,
				       edac_dev);
	if (ret)
		return ret;

	reri = edac_dev->pvt_info;
	spin_lock_init(&reri->lock);
	reri->base = base;

	ret = riscv_reri_init_records(dev, reri, count);
	if (ret)
		return ret;

	for (i = 0; i < reri->total_record; i++) {
		block = &edac_dev->blocks[i];
		block->block_attributes = riscv_reri_block_attrs;
		block->nr_attribs = ARRAY_SIZE(riscv_reri_block_attrs);
	}

	/* Everything the interrupt handlers use must be set up from here on */
	reri->edac_dev = edac_dev;
	edac_dev->dev = dev;
	edac_dev->mod_name = dev->driver->name;
	edac_dev->ctl_name = dev->driver->name;
	edac_dev->dev_name = dev_name(dev);
	edac_dev->edac_check = riscv_reri_check;

	if (high_irq > 0) {
		ret = devm_request_irq(dev, high_irq, riscv_reri_irq_handler, 0,
				       hi_name, reri);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to request hp interrupt\n");
	}

	if (low_irq > 0) {
		ret = devm_request_irq(dev, low_irq, riscv_reri_irq_handler, 0,
				       lo_name, reri);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to request lp interrupt\n");
	}

	/* edac_device_add_device() does not return an errno */
	if (edac_device_add_device(edac_dev))
		return dev_err_probe(dev, -ENXIO, "failed to register EDAC device\n");

	ret = devm_add_action_or_reset(dev, riscv_reri_del_device, dev);
	if (ret)
		return ret;

	riscv_reri_enable_signals(reri, high_irq > 0, low_irq > 0);

	ret = devm_add_action_or_reset(dev, riscv_reri_disable_signals,
				       reri);
	if (ret)
		return ret;

	return riscv_reri_debugfs_init(reri, edac_name);
}

static const struct of_device_id riscv_reri_of_match[] = {
	{ .compatible = "riscv,reri" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, riscv_reri_of_match);

static struct platform_driver riscv_reri_driver = {
	.probe = riscv_reri_probe,
	.driver = {
		.name = "riscv-reri",
		.of_match_table = riscv_reri_of_match,
	},
};
module_platform_driver(riscv_reri_driver);

MODULE_DESCRIPTION("RISC-V RERI EDAC driver");
MODULE_AUTHOR("Lianfeng Ouyang <lianfeng.ouyang@starfivetech.com>");
MODULE_LICENSE("GPL");
