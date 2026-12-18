// SPDX-License-Identifier: GPL-2.0
/*
 * Implement the AER root port service driver. The driver registers an IRQ
 * handler. When a root port triggers an AER interrupt, the IRQ handler
 * collects Root Port status and schedules work.
 *
 * Copyright (C) 2006 Intel Corp.
 *	Tom Long Nguyen (tom.l.nguyen@intel.com)
 *	Zhang Yanmin (yanmin.zhang@intel.com)
 *
 * (C) Copyright 2009 Hewlett-Packard Development Company, L.P.
 *    Andrew Patterson <andrew.patterson@hp.com>
 */

#define pr_fmt(fmt) "AER: " fmt
#define dev_fmt pr_fmt

#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/cache.h>
#include <linux/capability.h>
#include <linux/cper.h>
#include <linux/dev_printk.h>
#include <linux/pci.h>
#include <linux/pci-acpi.h>
#include <linux/sched.h>
#include <linux/security.h>
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/delay.h>
#include <linux/kfifo.h>
#include <linux/lockdep.h>
#include <linux/ratelimit.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/vmcore_info.h>
#include <acpi/apei.h>
#include <acpi/ghes.h>
#include <ras/ras_event.h>

#include "../pci.h"
#include "portdrv.h"

#define aer_printk(level, pdev, fmt, arg...) \
	dev_printk(level, &(pdev)->dev, fmt, ##arg)

#define AER_ERROR_SOURCES_MAX		128

#define AER_MAX_TYPEOF_COR_ERRS		16	/* as per PCI_ERR_COR_STATUS */
#define AER_MAX_TYPEOF_UNCOR_ERRS	32	/* as per PCI_ERR_UNCOR_STATUS*/

struct aer_err_source {
	u32 status;			/* PCI_ERR_ROOT_STATUS */
	u32 id;				/* PCI_ERR_ROOT_ERR_SRC */
	bool uncor_id_invalid;
	bool filter_uncor_severity;
};

struct aer_rpc {
	struct pci_dev *rpd;		/* Root Port device */
	DECLARE_KFIFO(aer_fifo, struct aer_err_source, AER_ERROR_SOURCES_MAX);
};

/* AER info for the device */
struct aer_info {

	/*
	 * Fields for all AER capable devices. They indicate the errors
	 * "as seen by this device". Note that this may mean that if an
	 * Endpoint is causing problems, the AER counters may increment
	 * at its link partner (e.g. Root Port) because the errors will be
	 * "seen" by the link partner and not the problematic Endpoint
	 * itself (which may report all counters as 0 as it never saw any
	 * problems).
	 */
	/* Counters for different type of correctable errors */
	u64 dev_cor_errs[AER_MAX_TYPEOF_COR_ERRS];
	/* Counters for different type of fatal uncorrectable errors */
	u64 dev_fatal_errs[AER_MAX_TYPEOF_UNCOR_ERRS];
	/* Counters for different type of nonfatal uncorrectable errors */
	u64 dev_nonfatal_errs[AER_MAX_TYPEOF_UNCOR_ERRS];
	/* Total number of ERR_COR sent by this device */
	u64 dev_total_cor_errs;
	/* Total number of ERR_FATAL sent by this device */
	u64 dev_total_fatal_errs;
	/* Total number of ERR_NONFATAL sent by this device */
	u64 dev_total_nonfatal_errs;

	/*
	 * Fields for Root Ports & Root Complex Event Collectors only; these
	 * indicate the total number of ERR_COR, ERR_FATAL, and ERR_NONFATAL
	 * messages received by the Root Port / Event Collector, INCLUDING the
	 * ones that are generated internally (by the Root Port itself)
	 */
	u64 rootport_total_cor_errs;
	u64 rootport_total_fatal_errs;
	u64 rootport_total_nonfatal_errs;

	/* Ratelimits for errors */
	struct ratelimit_state correctable_ratelimit;
	struct ratelimit_state nonfatal_ratelimit;

	/* Cached ECRC capability flags from PCI_ERR_CAP */
	bool ecrc_gen_cap;
	bool ecrc_chk_cap;

	/* Cached AER saved capability buffer (initialized before device_add) */
	struct pci_cap_saved_state *aer_save_state;

	/*
	 * Protects AER config RMWs and saved capability state.  Acquired with
	 * spin_lock_irqsave() because pci_restore_state() ->
	 * pci_restore_aer_state() can be invoked from timer softirqs, while
	 * kept separate from irq_lock so shared INTx aer_irq() handlers do not
	 * contend on multi-register AER config accesses.
	 * Lock order: pci_cfg_access_lock -> lock -> irq_lock -> pci_ops /
	 * pci_lock.
	 */
	spinlock_t lock;	/* Protects AER config RMWs and saved state */

	/*
	 * Regular spinlock_t (not raw_spinlock_t) because pci_ops on
	 * CONFIG_PCI_LOCKLESS_CONFIG architectures may take non-raw spinlocks,
	 * and aer_irq() is force-threaded on PREEMPT_RT (no IRQF_NO_THREAD).
	 * Placed on its own cacheline together with the IRQ-hot fields below
	 * to avoid false sharing with lock and ratelimit state.
	 */
	spinlock_t irq_lock ____cacheline_aligned_in_smp; /* aer_irq() lock */

	/* Desired PCI_ERR_ROOT_COMMAND interrupt enable bits [2:0] and binding */
	u32 root_err_cmd;
	u32 fast_cmd;		/* Lockless aer_irq() enabled-class superset */
	bool aer_irq_bound;
	bool aer_irq_enabled;
};

/*
 * PCIe r7.0, sec 7.8.4.3 (Table 7-149) and sec 7.8.4.4 (Table 7-150):
 * Defined Uncorrectable Error bits are [4..5, 12..31].  Bit 0 is Undefined
 * (system software must write 1b in Uncorrectable Error Mask and preserve
 * or ignore on read).  Bits [3:1] and [11:6] are RsvdP.
 */
#define AER_UNCOR_VALID_MASK		(PCI_ERR_UNC_DLP |		\
					 PCI_ERR_UNC_SURPDN |		\
					 PCI_ERR_UNC_POISON_TLP |	\
					 PCI_ERR_UNC_FCP |		\
					 PCI_ERR_UNC_COMP_TIME |	\
					 PCI_ERR_UNC_COMP_ABORT |	\
					 PCI_ERR_UNC_UNX_COMP |		\
					 PCI_ERR_UNC_RX_OVER |		\
					 PCI_ERR_UNC_MALF_TLP |		\
					 PCI_ERR_UNC_ECRC |		\
					 PCI_ERR_UNC_UNSUP |		\
					 PCI_ERR_UNC_ACSV |		\
					 PCI_ERR_UNC_INTN |		\
					 PCI_ERR_UNC_MCBTLP |		\
					 PCI_ERR_UNC_ATOMEG |		\
					 PCI_ERR_UNC_TLPPRE |		\
					 PCI_ERR_UNC_POISON_BLK |	\
					 PCI_ERR_UNC_DMWR_BLK |		\
					 PCI_ERR_UNC_IDE_CHECK |	\
					 PCI_ERR_UNC_MISR_IDE |		\
					 PCI_ERR_UNC_PCRC_CHECK |	\
					 PCI_ERR_UNC_XLAT_BLK)
#define AER_UNCOR_RSVDP_MASK		(~(AER_UNCOR_VALID_MASK |	\
					   PCI_ERR_UNC_UND))

/*
 * PCIe r7.0, sec 7.8.4.6 (Table 7-152):
 * Defined Correctable Error bits are [0, 6..8, 12..15].  All other bits
 * are RsvdP.
 */
#define AER_COR_VALID_MASK		(PCI_ERR_COR_RCVR |		\
					 PCI_ERR_COR_BAD_TLP |		\
					 PCI_ERR_COR_BAD_DLLP |		\
					 PCI_ERR_COR_REP_ROLL |		\
					 PCI_ERR_COR_REP_TIMER |	\
					 PCI_ERR_COR_ADV_NFAT |		\
					 PCI_ERR_COR_INTERNAL |		\
					 PCI_ERR_COR_LOG_OVER)
#define AER_COR_RSVDP_MASK		(~AER_COR_VALID_MASK)

static_assert(AER_UNCOR_VALID_MASK == 0xfffff030U);
static_assert(AER_UNCOR_RSVDP_MASK == 0x00000fceU);
static_assert(AER_COR_VALID_MASK == 0x0000f1c1U);

enum pci_aer_save_idx {
	AER_SAVE_UNCOR_MASK = 0,
	AER_SAVE_UNCOR_SEVER = 1,
	AER_SAVE_COR_MASK = 2,
	AER_SAVE_CAP = 3,
	AER_SAVE_ROOT_COMMAND = 4,
};

#define AER_ANFE			(PCI_ERR_UNC_UNX_COMP |		\
					PCI_ERR_UNC_ATOMEG |		\
					PCI_ERR_UNC_DMWR_BLK)

#define AER_POSSIBLE_ANFE		(PCI_ERR_UNC_POISON_TLP |	\
					PCI_ERR_UNC_POISON_BLK |	\
					PCI_ERR_UNC_ECRC |		\
					PCI_ERR_UNC_UNSUP |		\
					PCI_ERR_UNC_COMP_TIME |		\
					PCI_ERR_UNC_COMP_ABORT |	\
					PCI_ERR_UNC_ACSV |		\
					PCI_ERR_UNC_TLPPRE |		\
					PCI_ERR_UNC_PCRC_CHECK)

#define AER_LOG_TLP_MASKS		(PCI_ERR_UNC_POISON_TLP|	\
					PCI_ERR_UNC_POISON_BLK |	\
					PCI_ERR_UNC_ECRC|		\
					PCI_ERR_UNC_UNSUP|		\
					PCI_ERR_UNC_COMP_ABORT|		\
					PCI_ERR_UNC_UNX_COMP|		\
					PCI_ERR_UNC_ACSV |		\
					PCI_ERR_UNC_MCBTLP |		\
					PCI_ERR_UNC_ATOMEG |		\
					PCI_ERR_UNC_DMWR_BLK |		\
					PCI_ERR_UNC_XLAT_BLK |		\
					PCI_ERR_UNC_TLPPRE |		\
					PCI_ERR_UNC_MALF_TLP |		\
					PCI_ERR_UNC_IDE_CHECK |		\
					PCI_ERR_UNC_MISR_IDE |		\
					PCI_ERR_UNC_PCRC_CHECK)

#define SYSTEM_ERROR_INTR_ON_MESG_MASK	(PCI_EXP_RTCTL_SECEE|	\
					PCI_EXP_RTCTL_SENFEE|	\
					PCI_EXP_RTCTL_SEFEE)
#define ROOT_PORT_INTR_ON_MESG_MASK	(PCI_ERR_ROOT_CMD_COR_EN|	\
					PCI_ERR_ROOT_CMD_NONFATAL_EN|	\
					PCI_ERR_ROOT_CMD_FATAL_EN)
#define ERR_COR_ID(d)			(d & 0xffff)
#define ERR_UNCOR_ID(d)			(d >> 16)

#define AER_ERR_STATUS_MASK		(PCI_ERR_ROOT_UNCOR_RCV |	\
					PCI_ERR_ROOT_COR_RCV |		\
					PCI_ERR_ROOT_MULTI_COR_RCV |	\
					PCI_ERR_ROOT_MULTI_UNCOR_RCV)
#define AER_ROOT_COR_STATUS_MASK	(PCI_ERR_ROOT_COR_RCV |		\
					 PCI_ERR_ROOT_MULTI_COR_RCV)
#define AER_ROOT_UNCOR_STATUS_MASK	(PCI_ERR_ROOT_UNCOR_RCV |	\
					 PCI_ERR_ROOT_MULTI_UNCOR_RCV |	\
					 PCI_ERR_ROOT_FIRST_FATAL |	\
					 PCI_ERR_ROOT_NONFATAL_RCV |	\
					 PCI_ERR_ROOT_FATAL_RCV)
#define AER_ROOT_ERR_STATUS_MASK	(AER_ROOT_COR_STATUS_MASK |	\
					 AER_ROOT_UNCOR_STATUS_MASK)

static const u8 severity2devsta[] = {
	[AER_NONFATAL]    = PCI_EXP_DEVSTA_NFED,
	[AER_FATAL]       = PCI_EXP_DEVSTA_FED,
	[AER_CORRECTABLE] = PCI_EXP_DEVSTA_CED,
};

static bool pcie_aer_disable;
static pci_ers_result_t aer_root_reset(struct pci_dev *dev);

void pci_no_aer(void)
{
	pcie_aer_disable = true;
}

bool pci_aer_available(void)
{
	return !pcie_aer_disable && pci_msi_enabled();
}

#ifdef CONFIG_PCIE_ECRC

#define ECRC_POLICY_DEFAULT 0		/* ECRC set by BIOS */
#define ECRC_POLICY_OFF     1		/* ECRC off for performance */
#define ECRC_POLICY_ON      2		/* ECRC on for data integrity */

static int ecrc_policy = ECRC_POLICY_DEFAULT;

static const char * const ecrc_policy_str[] = {
	[ECRC_POLICY_DEFAULT] = "bios",
	[ECRC_POLICY_OFF] = "off",
	[ECRC_POLICY_ON] = "on"
};

/**
 * enable_ecrc_checking - enable PCIe ECRC checking for a device
 * @dev: the PCI device
 *
 * Return: 0 on success, or negative on failure.
 */
static int enable_ecrc_checking(struct pci_dev *dev)
{
	int aer = dev->aer_cap;
	u32 reg32;

	if (!aer)
		return -ENODEV;

	pci_read_config_dword(dev, aer + PCI_ERR_CAP, &reg32);
	if (reg32 & PCI_ERR_CAP_ECRC_GENC)
		reg32 |= PCI_ERR_CAP_ECRC_GENE;
	if (reg32 & PCI_ERR_CAP_ECRC_CHKC)
		reg32 |= PCI_ERR_CAP_ECRC_CHKE;
	pci_write_config_dword(dev, aer + PCI_ERR_CAP, reg32);

	return 0;
}

/**
 * disable_ecrc_checking - disable PCIe ECRC checking for a device
 * @dev: the PCI device
 *
 * Return: 0 on success, or negative on failure.
 */
static int disable_ecrc_checking(struct pci_dev *dev)
{
	int aer = dev->aer_cap;
	u32 reg32;

	if (!aer)
		return -ENODEV;

	pci_read_config_dword(dev, aer + PCI_ERR_CAP, &reg32);
	reg32 &= ~(PCI_ERR_CAP_ECRC_GENE | PCI_ERR_CAP_ECRC_CHKE);
	pci_write_config_dword(dev, aer + PCI_ERR_CAP, reg32);

	return 0;
}

/**
 * pcie_set_ecrc_checking - set/unset PCIe ECRC checking for a device based
 * on global policy
 * @dev: the PCI device
 */
void pcie_set_ecrc_checking(struct pci_dev *dev)
{
	if (!pcie_aer_is_native(dev))
		return;

	switch (ecrc_policy) {
	case ECRC_POLICY_DEFAULT:
		return;
	case ECRC_POLICY_OFF:
		disable_ecrc_checking(dev);
		break;
	case ECRC_POLICY_ON:
		enable_ecrc_checking(dev);
		break;
	default:
		return;
	}
}

/**
 * pcie_ecrc_get_policy - parse kernel command-line ecrc option
 * @str: ECRC policy from kernel command line to use
 */
void pcie_ecrc_get_policy(char *str)
{
	int i;

	i = match_string(ecrc_policy_str, ARRAY_SIZE(ecrc_policy_str), str);
	if (i < 0)
		return;

	ecrc_policy = i;
}
#endif	/* CONFIG_PCIE_ECRC */

int pcie_aer_is_native(struct pci_dev *dev)
{
	struct pci_host_bridge *host = pci_find_host_bridge(dev->bus);

	return host->native_aer;
}
EXPORT_SYMBOL_NS_GPL(pcie_aer_is_native, "CXL");

static int pci_enable_pcie_error_reporting(struct pci_dev *dev)
{
	int rc;

	if (!pcie_aer_is_native(dev))
		return -EIO;

	rc = pcie_capability_set_word(dev, PCI_EXP_DEVCTL, PCI_EXP_AER_FLAGS);
	return pcibios_err_to_errno(rc);
}

int pci_aer_clear_nonfatal_status(struct pci_dev *dev)
{
	int aer = dev->aer_cap;
	u32 status, sev;

	if (!aer || !pcie_aer_is_native(dev))
		return -EIO;

	/* Clear status bits for ERR_NONFATAL errors only */
	pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_STATUS, &status);
	pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_SEVER, &sev);
	status &= ~sev;
	if (status)
		pci_write_config_dword(dev, aer + PCI_ERR_UNCOR_STATUS, status);

	return 0;
}
EXPORT_SYMBOL_GPL(pci_aer_clear_nonfatal_status);

void pci_aer_clear_fatal_status(struct pci_dev *dev)
{
	int aer = dev->aer_cap;
	u32 status, sev;

	if (!aer || !pcie_aer_is_native(dev))
		return;

	/* Clear status bits for ERR_FATAL errors only */
	pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_STATUS, &status);
	pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_SEVER, &sev);
	status &= sev;
	if (status)
		pci_write_config_dword(dev, aer + PCI_ERR_UNCOR_STATUS, status);
}

u32 pci_aer_root_err_cmd(struct pci_dev *dev)
{
	struct pci_dev *root;
	unsigned long flags;
	u32 cmd;

	if (pci_is_pcie(dev) && pci_pcie_type(dev) == PCI_EXP_TYPE_RC_EC)
		root = dev;
	else if (pci_is_pcie(dev) && pci_pcie_type(dev) == PCI_EXP_TYPE_RC_END)
		root = dev->rcec;
	else
		root = pcie_find_root_port(dev);

	if (!root || !root->aer_info)
		return ROOT_PORT_INTR_ON_MESG_MASK;

	spin_lock_irqsave(&root->aer_info->irq_lock, flags);
	cmd = root->aer_info->root_err_cmd & ROOT_PORT_INTR_ON_MESG_MASK;
	spin_unlock_irqrestore(&root->aer_info->irq_lock, flags);

	return cmd;
}

static bool aer_root_status_matches_cmd(u32 cmd, u32 raw_status)
{
	if ((cmd & PCI_ERR_ROOT_CMD_COR_EN) &&
	    (raw_status & AER_ROOT_COR_STATUS_MASK))
		return true;

	if ((cmd & PCI_ERR_ROOT_CMD_NONFATAL_EN) &&
	    (raw_status & PCI_ERR_ROOT_NONFATAL_RCV))
		return true;

	if ((cmd & PCI_ERR_ROOT_CMD_FATAL_EN) &&
	    (raw_status & PCI_ERR_ROOT_FATAL_RCV))
		return true;

	if ((cmd & PCI_ERR_ROOT_CMD_NONFATAL_EN) &&
	    (cmd & PCI_ERR_ROOT_CMD_FATAL_EN) &&
	    (raw_status & (PCI_ERR_ROOT_UNCOR_RCV |
			   PCI_ERR_ROOT_MULTI_UNCOR_RCV)))
		return true;

	return false;
}

/*
 * Filter PCI_ERR_ROOT_STATUS against the enabled OS interrupt classes in
 * PCI_ERR_ROOT_COMMAND[2:0] (PCIe r7.0, sec 6.2.4.1.2 & sec 7.8.4.10
 * Table 7-156).  Returns the status bits to queue for aer_isr_one_error()
 * (0 if no enabled class has a pending error), and stores the RW1CS bits
 * to acknowledge in *@clear_status without disturbing disabled classes or
 * SFW bits [10:9].
 *
 * Also sets *@uncor_id_invalid when ERR_SRC[31:16] does not belong to an
 * enabled uncorrectable class (lingering UNCOR_RCV == 0 drain or half-enabled
 * class whose FIRST_FATAL bit disagrees with the enabled class), and sets
 * *@filter_uncor_severity when only one of Non-Fatal/Fatal is enabled or when
 * draining a lingering single-class latch (UNCOR_RCV == 0) so source discovery
 * and error info reading filter against PCI_ERR_UNCOR_SEVER without affecting
 * default both-enabled interrupts.
 */
static u32 aer_filter_root_status(u32 cmd, u32 raw_status, u32 *clear_status,
				  bool *uncor_id_invalid,
				  bool *filter_uncor_severity)
{
	bool nf_en = !!(cmd & PCI_ERR_ROOT_CMD_NONFATAL_EN);
	bool fatal_en = !!(cmd & PCI_ERR_ROOT_CMD_FATAL_EN);
	bool nf_active = nf_en && (raw_status & PCI_ERR_ROOT_NONFATAL_RCV);
	bool fatal_active = fatal_en && (raw_status & PCI_ERR_ROOT_FATAL_RCV);
	bool uncor_legacy = nf_en && fatal_en &&
			    (raw_status & (PCI_ERR_ROOT_UNCOR_RCV |
					   PCI_ERR_ROOT_MULTI_UNCOR_RCV));
	u32 queued = 0;
	u32 clear = 0;

	*uncor_id_invalid = false;
	*filter_uncor_severity = false;

	if ((cmd & PCI_ERR_ROOT_CMD_COR_EN) &&
	    (raw_status & AER_ROOT_COR_STATUS_MASK)) {
		u32 cor = raw_status & AER_ROOT_COR_STATUS_MASK;

		clear |= cor;
		queued |= cor;
	}

	if (nf_active || fatal_active || uncor_legacy) {
		u32 shared = raw_status & (PCI_ERR_ROOT_UNCOR_RCV |
					   PCI_ERR_ROOT_MULTI_UNCOR_RCV |
					   PCI_ERR_ROOT_FIRST_FATAL);
		bool id_invalid =
			!(raw_status & PCI_ERR_ROOT_UNCOR_RCV) ||
			((nf_en != fatal_en) &&
			 ((nf_active && !fatal_active &&
			   (raw_status & PCI_ERR_ROOT_FIRST_FATAL)) ||
			  (!nf_active && fatal_active &&
			   !(raw_status & PCI_ERR_ROOT_FIRST_FATAL))));

		clear |= shared;
		if (nf_active || uncor_legacy)
			clear |= raw_status & PCI_ERR_ROOT_NONFATAL_RCV;
		if (fatal_active || uncor_legacy)
			clear |= raw_status & PCI_ERR_ROOT_FATAL_RCV;

		queued |= PCI_ERR_ROOT_UNCOR_RCV;
		if ((raw_status & PCI_ERR_ROOT_MULTI_UNCOR_RCV) ||
		    id_invalid || (nf_active && fatal_active))
			queued |= PCI_ERR_ROOT_MULTI_UNCOR_RCV;
		if (nf_active)
			queued |= PCI_ERR_ROOT_NONFATAL_RCV;
		if (fatal_active)
			queued |= PCI_ERR_ROOT_FATAL_RCV |
				  (raw_status & PCI_ERR_ROOT_FIRST_FATAL);

		*uncor_id_invalid = id_invalid;
		*filter_uncor_severity =
			(nf_en != fatal_en) ||
			(!(raw_status & PCI_ERR_ROOT_UNCOR_RCV) &&
			 (nf_active != fatal_active));
	}

	*clear_status = clear;
	return queued;
}

static int aer_clear_root_status_for_cmd(struct pci_dev *dev, u32 cmd)
{
	int aer = dev->aer_cap;
	u32 status, clear_status;
	bool id_invalid, filter_sev;
	int ret;

	cmd &= ROOT_PORT_INTR_ON_MESG_MASK;
	if (!aer || !cmd)
		return 0;

	/*
	 * Read PCI_ERR_ROOT_STATUS first and only W1C currently set bits
	 * belonging to enabled classes: this preserves disabled error-class
	 * latches and PCIe r7.0 RC ECS SFW bits [10:9], avoids writing
	 * 0xffffffff on disconnect, and avoids toggling unset bits under
	 * aer_inject's XOR RW1CS emulation.
	 */
	ret = pci_read_config_dword(dev, aer + PCI_ERR_ROOT_STATUS, &status);
	if (ret)
		return pcibios_err_to_errno(ret);
	if (PCI_POSSIBLE_ERROR(status))
		return -ENODEV;

	aer_filter_root_status(cmd, status, &clear_status, &id_invalid,
			       &filter_sev);
	if (!clear_status)
		return 0;

	ret = pci_write_config_dword(dev, aer + PCI_ERR_ROOT_STATUS,
				     clear_status);
	return ret ? pcibios_err_to_errno(ret) : 0;
}

/**
 * pci_aer_raw_clear_status - Clear AER error registers.
 * @dev: the PCI device
 *
 * Clear AER error status registers unconditionally, regardless of
 * whether they're owned by firmware or the OS.
 *
 * Return: 0 on success, or negative on failure.
 */
int pci_aer_raw_clear_status(struct pci_dev *dev)
{
	int aer = dev->aer_cap;
	u32 status;
	int port_type;

	if (!aer)
		return -EIO;

	port_type = pci_pcie_type(dev);
	if (port_type == PCI_EXP_TYPE_ROOT_PORT ||
	    port_type == PCI_EXP_TYPE_RC_EC) {
		struct aer_info *info = dev->aer_info;

		if (info) {
			unsigned long flags;

			spin_lock_irqsave(&info->irq_lock, flags);
			aer_clear_root_status_for_cmd(dev, info->root_err_cmd);
			spin_unlock_irqrestore(&info->irq_lock, flags);
		} else {
			u32 cmd = ROOT_PORT_INTR_ON_MESG_MASK;

			aer_clear_root_status_for_cmd(dev, cmd);
		}
	}

	if (!pci_read_config_dword(dev, aer + PCI_ERR_COR_STATUS, &status) &&
	    !PCI_POSSIBLE_ERROR(status) && status)
		pci_write_config_dword(dev, aer + PCI_ERR_COR_STATUS, status);

	if (!pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_STATUS, &status) &&
	    !PCI_POSSIBLE_ERROR(status) && status)
		pci_write_config_dword(dev, aer + PCI_ERR_UNCOR_STATUS, status);

	return 0;
}

int pci_aer_clear_status(struct pci_dev *dev)
{
	if (!pcie_aer_is_native(dev))
		return -EIO;

	return pci_aer_raw_clear_status(dev);
}

static struct pci_cap_saved_state *pci_aer_get_save_state(struct pci_dev *dev)
{
	if (dev->aer_info && dev->aer_info->aer_save_state)
		return dev->aer_info->aer_save_state;

	return pci_find_saved_ext_cap(dev, PCI_EXT_CAP_ID_ERR);
}

static void __pci_save_aer_state(struct pci_dev *dev,
				 struct pci_cap_saved_state *save_state, int n)
{
	int aer = dev->aer_cap;
	u32 *cap = &save_state->cap.data[0];

	pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_MASK,
			      &cap[AER_SAVE_UNCOR_MASK]);
	pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_SEVER,
			      &cap[AER_SAVE_UNCOR_SEVER]);
	pci_read_config_dword(dev, aer + PCI_ERR_COR_MASK,
			      &cap[AER_SAVE_COR_MASK]);
	pci_read_config_dword(dev, aer + PCI_ERR_CAP, &cap[AER_SAVE_CAP]);
	if (n == 5)
		pci_read_config_dword(dev, aer + PCI_ERR_ROOT_COMMAND,
				      &cap[AER_SAVE_ROOT_COMMAND]);
}

void pci_save_aer_state(struct pci_dev *dev)
{
	struct pci_cap_saved_state *save_state;
	int n = pcie_cap_has_rtctl(dev) ? 5 : 4;

	if (!dev->aer_cap)
		return;

	save_state = pci_aer_get_save_state(dev);
	if (!save_state || save_state->cap.size < n * sizeof(u32))
		return;

	if (dev->aer_info) {
		unsigned long flags;

		spin_lock_irqsave(&dev->aer_info->lock, flags);
		__pci_save_aer_state(dev, save_state, n);
		spin_unlock_irqrestore(&dev->aer_info->lock, flags);
	} else {
		__pci_save_aer_state(dev, save_state, n);
	}
}

static void __pci_restore_aer_state(struct pci_dev *dev,
				    struct pci_cap_saved_state *save_state,
				    int n)
{
	int aer = dev->aer_cap;
	u32 *cap = &save_state->cap.data[0];

	pci_write_config_dword(dev, aer + PCI_ERR_UNCOR_MASK,
			       cap[AER_SAVE_UNCOR_MASK]);
	pci_write_config_dword(dev, aer + PCI_ERR_UNCOR_SEVER,
			       cap[AER_SAVE_UNCOR_SEVER]);
	pci_write_config_dword(dev, aer + PCI_ERR_COR_MASK,
			       cap[AER_SAVE_COR_MASK]);
	pci_write_config_dword(dev, aer + PCI_ERR_CAP, cap[AER_SAVE_CAP]);
	if (n == 5) {
		u32 cmd = cap[AER_SAVE_ROOT_COMMAND];

		/*
		 * Keep root_err_cmd and AER driver IRQ state authoritative for
		 * OS interrupt enable bits [2:0] on native AER devices so
		 * restoring a stale or loaded snapshot cannot re-enable HW
		 * interrupts after aer_remove() or aer_disable_irq() or desync
		 * from root_err_cmd, while preserving [31:3] (e.g. SFW bits).
		 */
		if (dev->aer_info) {
			u32 prev_fast, readback, hw_cmd = 0;
			bool native = pci_aer_available() &&
				      pcie_aer_is_native(dev);

			lockdep_assert_held(&dev->aer_info->lock);
			spin_lock(&dev->aer_info->irq_lock);
			if (native) {
				prev_fast = dev->aer_info->fast_cmd;
				cmd &= ~ROOT_PORT_INTR_ON_MESG_MASK;
				if (dev->aer_info->aer_irq_bound &&
				    dev->aer_info->aer_irq_enabled) {
					hw_cmd = dev->aer_info->root_err_cmd &
						 ROOT_PORT_INTR_ON_MESG_MASK;
					cmd |= hw_cmd;
				}
				cap[AER_SAVE_ROOT_COMMAND] = cmd;
				WRITE_ONCE(dev->aer_info->fast_cmd,
					   prev_fast | hw_cmd);
				/* Publish fast_cmd before writing HW cmd. */
				wmb();
			}
			pci_write_config_dword(dev, aer + PCI_ERR_ROOT_COMMAND,
					       cmd);
			if (native) {
				/*
				 * Flush posted ECAM write before narrowing
				 * fast_cmd.
				 */
				pci_read_config_dword(dev,
						      aer + PCI_ERR_ROOT_COMMAND,
						      &readback);
				/* Order ECAM readback before fast_cmd store. */
				mb();
				WRITE_ONCE(dev->aer_info->fast_cmd, hw_cmd);
			}
			spin_unlock(&dev->aer_info->irq_lock);
		} else {
			pci_write_config_dword(dev, aer + PCI_ERR_ROOT_COMMAND,
					       cmd);
		}
	}
}

void pci_restore_aer_state(struct pci_dev *dev)
{
	struct pci_cap_saved_state *save_state;
	int n = pcie_cap_has_rtctl(dev) ? 5 : 4;

	if (!dev->aer_cap)
		return;

	save_state = pci_aer_get_save_state(dev);
	if (!save_state || save_state->cap.size < n * sizeof(u32))
		return;

	if (dev->aer_info) {
		unsigned long flags;

		spin_lock_irqsave(&dev->aer_info->lock, flags);
		__pci_restore_aer_state(dev, save_state, n);
		spin_unlock_irqrestore(&dev->aer_info->lock, flags);
	} else {
		__pci_restore_aer_state(dev, save_state, n);
	}
}

void pci_aer_store_saved_state(struct pci_dev *dev,
			       struct pci_cap_saved_data *dst,
			       const struct pci_cap_saved_data *src)
{
	size_t len = sizeof(*src) + src->size;

	if (dev->aer_info) {
		unsigned long flags;

		spin_lock_irqsave(&dev->aer_info->lock, flags);
		memcpy(dst, src, len);
		spin_unlock_irqrestore(&dev->aer_info->lock, flags);
	} else {
		memcpy(dst, src, len);
	}
}

void pci_aer_load_saved_state(struct pci_dev *dev,
			      struct pci_cap_saved_data *dst,
			      const struct pci_cap_saved_data *src)
{
	if (dev->aer_info) {
		unsigned long flags;

		spin_lock_irqsave(&dev->aer_info->lock, flags);
		memcpy(dst->data, src->data, dst->size);
		spin_unlock_irqrestore(&dev->aer_info->lock, flags);
	} else {
		memcpy(dst->data, src->data, dst->size);
	}
}

static void pci_aer_update_saved_reg_locked(struct pci_dev *dev,
					    enum pci_aer_save_idx idx, u32 val)
{
	struct pci_cap_saved_state *save_state;

	lockdep_assert_held(&dev->aer_info->lock);

	if (idx == AER_SAVE_ROOT_COMMAND && !pcie_cap_has_rtctl(dev))
		return;

	save_state = dev->aer_info->aer_save_state;
	if (!save_state || save_state->cap.size < (idx + 1) * sizeof(u32))
		return;

	save_state->cap.data[idx] = val;
}

void pci_aer_init(struct pci_dev *dev)
{
	u32 capctl;
	int n;

	if (!pci_is_pcie(dev))
		return;

	dev->aer_info = kzalloc_obj(*dev->aer_info);
	if (!dev->aer_info)
		return;

	spin_lock_init(&dev->aer_info->lock);
	spin_lock_init(&dev->aer_info->irq_lock);
	ratelimit_state_init(&dev->aer_info->correctable_ratelimit,
			     DEFAULT_RATELIMIT_INTERVAL, DEFAULT_RATELIMIT_BURST);
	ratelimit_state_init(&dev->aer_info->nonfatal_ratelimit,
			     DEFAULT_RATELIMIT_INTERVAL, DEFAULT_RATELIMIT_BURST);
	dev->aer_info->root_err_cmd = ROOT_PORT_INTR_ON_MESG_MASK;

	dev->aer_cap = pci_find_ext_capability(dev, PCI_EXT_CAP_ID_ERR);
	if (!dev->aer_cap)
		goto enable;

	if (!pci_read_config_dword(dev, dev->aer_cap + PCI_ERR_CAP, &capctl) &&
	    !PCI_POSSIBLE_ERROR(capctl)) {
		dev->aer_info->ecrc_gen_cap = !!(capctl & PCI_ERR_CAP_ECRC_GENC);
		dev->aer_info->ecrc_chk_cap = !!(capctl & PCI_ERR_CAP_ECRC_CHKC);
	}

	/*
	 * We save/restore PCI_ERR_UNCOR_MASK, PCI_ERR_UNCOR_SEVER,
	 * PCI_ERR_COR_MASK, and PCI_ERR_CAP.  Root and Root Complex Event
	 * Collectors also implement PCI_ERR_ROOT_COMMAND (PCIe r6.0, sec
	 * 7.8.4.9).
	 */
	n = pcie_cap_has_rtctl(dev) ? 5 : 4;
	pci_add_ext_cap_save_buffer(dev, PCI_EXT_CAP_ID_ERR, sizeof(u32) * n);
	dev->aer_info->aer_save_state =
		pci_find_saved_ext_cap(dev, PCI_EXT_CAP_ID_ERR);

	/*
	 * Advisory Non-Fatal Errors are masked by default (PCIe r7.0, sec
	 * 7.8.4.6).
	 */
	if (pcie_aer_is_native(dev) && dev->devcap & PCI_EXP_DEVCAP_RBER &&
	    !dev->no_aer_anfe)
		pci_clear_and_set_config_dword(dev,
					       dev->aer_cap + PCI_ERR_COR_MASK,
					       PCI_ERR_COR_ADV_NFAT, 0);

	pci_aer_clear_status(dev);
enable:
	if (pcie_aer_is_native(dev))
		pcie_clear_device_status(dev);

	if (pci_aer_available())
		pci_enable_pcie_error_reporting(dev);

	pcie_set_ecrc_checking(dev);
}

void pci_aer_exit(struct pci_dev *dev)
{
	kfree(dev->aer_info);
	dev->aer_info = NULL;
}

#define AER_AGENT_RECEIVER		0
#define AER_AGENT_REQUESTER		1
#define AER_AGENT_COMPLETER		2
#define AER_AGENT_TRANSMITTER		3
#define AER_AGENT_COMPONENT		4
#define AER_AGENT_UNDEF			5

#define AER_AGENT_REQUESTER_MASK(t)	((t == AER_CORRECTABLE) ?	\
	0 : PCI_ERR_UNC_COMP_TIME)
#define AER_AGENT_COMPLETER_MASK(t)	((t == AER_CORRECTABLE) ?	\
	0 : PCI_ERR_UNC_COMP_ABORT)
#define AER_AGENT_TRANSMITTER_MASK(t)	((t == AER_CORRECTABLE) ?	\
	(PCI_ERR_COR_REP_ROLL|PCI_ERR_COR_REP_TIMER) :			\
	(PCI_ERR_UNC_POISON_BLK|PCI_ERR_UNC_ATOMEG|			\
	 PCI_ERR_UNC_DMWR_BLK|PCI_ERR_UNC_XLAT_BLK|			\
	 PCI_ERR_UNC_TLPPRE))
#define AER_AGENT_COMPONENT_MASK(t)	((t == AER_CORRECTABLE) ?	\
	(PCI_ERR_COR_INTERNAL|PCI_ERR_COR_LOG_OVER) :			\
	(PCI_ERR_UNC_INTN|PCI_ERR_UNC_SURPDN))
#define AER_AGENT_UNDEF_MASK(t)		((t == AER_CORRECTABLE) ?	\
	PCI_ERR_COR_ADV_NFAT : 0)


#define AER_GET_AGENT(t, e)						\
	((e & AER_AGENT_COMPLETER_MASK(t)) ? AER_AGENT_COMPLETER :	\
	(e & AER_AGENT_REQUESTER_MASK(t)) ? AER_AGENT_REQUESTER :	\
	(e & AER_AGENT_TRANSMITTER_MASK(t)) ? AER_AGENT_TRANSMITTER :	\
	(e & AER_AGENT_COMPONENT_MASK(t)) ? AER_AGENT_COMPONENT :	\
	(e & AER_AGENT_UNDEF_MASK(t)) ? AER_AGENT_UNDEF :		\
	AER_AGENT_RECEIVER)

#define AER_PHYSICAL_LAYER_ERROR	0
#define AER_DATA_LINK_LAYER_ERROR	1
#define AER_TRANSACTION_LAYER_ERROR	2
#define AER_GENERAL_ERROR		3
#define AER_UNDEF_ERROR			4

#define AER_PHYSICAL_LAYER_ERROR_MASK(t) ((t == AER_CORRECTABLE) ?	\
	PCI_ERR_COR_RCVR : 0)
#define AER_DATA_LINK_LAYER_ERROR_MASK(t) ((t == AER_CORRECTABLE) ?	\
	(PCI_ERR_COR_BAD_TLP|						\
	PCI_ERR_COR_BAD_DLLP|						\
	PCI_ERR_COR_REP_ROLL|						\
	PCI_ERR_COR_REP_TIMER) : (PCI_ERR_UNC_DLP|PCI_ERR_UNC_SURPDN))
#define AER_GENERAL_ERROR_MASK(t)  ((t == AER_CORRECTABLE) ?		\
	(PCI_ERR_COR_INTERNAL|PCI_ERR_COR_LOG_OVER) : PCI_ERR_UNC_INTN)
#define AER_UNDEF_ERROR_MASK(t)  ((t == AER_CORRECTABLE) ?		\
	PCI_ERR_COR_ADV_NFAT : 0)

#define AER_GET_LAYER_ERROR(t, e)					\
	((e & AER_PHYSICAL_LAYER_ERROR_MASK(t)) ? AER_PHYSICAL_LAYER_ERROR : \
	(e & AER_DATA_LINK_LAYER_ERROR_MASK(t)) ? AER_DATA_LINK_LAYER_ERROR : \
	(e & AER_GENERAL_ERROR_MASK(t)) ? AER_GENERAL_ERROR :		\
	(e & AER_UNDEF_ERROR_MASK(t)) ? AER_UNDEF_ERROR :		\
	AER_TRANSACTION_LAYER_ERROR)

/*
 * AER error strings
 */
static const char * const aer_error_severity_string[] = {
	"Uncorrectable (Non-Fatal)",
	"Uncorrectable (Fatal)",
	"Correctable"
};

static const char *aer_error_layer[] = {
	"Physical Layer",
	"Data Link Layer",
	"Transaction Layer",
	"General",
	"",
};

static const char *aer_correctable_error_string[] = {
	"RxErr",			/* Bit Position 0	*/
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	"BadTLP",			/* Bit Position 6	*/
	"BadDLLP",			/* Bit Position 7	*/
	"Rollover",			/* Bit Position 8	*/
	NULL,
	NULL,
	NULL,
	"Timeout",			/* Bit Position 12	*/
	"NonFatalErr",			/* Bit Position 13	*/
	"CorrIntErr",			/* Bit Position 14	*/
	"HeaderOF",			/* Bit Position 15	*/
	NULL,				/* Bit Position 16	*/
	NULL,				/* Bit Position 17	*/
	NULL,				/* Bit Position 18	*/
	NULL,				/* Bit Position 19	*/
	NULL,				/* Bit Position 20	*/
	NULL,				/* Bit Position 21	*/
	NULL,				/* Bit Position 22	*/
	NULL,				/* Bit Position 23	*/
	NULL,				/* Bit Position 24	*/
	NULL,				/* Bit Position 25	*/
	NULL,				/* Bit Position 26	*/
	NULL,				/* Bit Position 27	*/
	NULL,				/* Bit Position 28	*/
	NULL,				/* Bit Position 29	*/
	NULL,				/* Bit Position 30	*/
	NULL,				/* Bit Position 31	*/
};

static const char *aer_uncorrectable_error_string[] = {
	"Undefined",			/* Bit Position 0	*/
	NULL,
	NULL,
	NULL,
	"DLP",				/* Bit Position 4	*/
	"SDES",				/* Bit Position 5	*/
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	"TLP",				/* Bit Position 12	*/
	"FCP",				/* Bit Position 13	*/
	"CmpltTO",			/* Bit Position 14	*/
	"CmpltAbrt",			/* Bit Position 15	*/
	"UnxCmplt",			/* Bit Position 16	*/
	"RxOF",				/* Bit Position 17	*/
	"MalfTLP",			/* Bit Position 18	*/
	"ECRC",				/* Bit Position 19	*/
	"UnsupReq",			/* Bit Position 20	*/
	"ACSViol",			/* Bit Position 21	*/
	"UncorrIntErr",			/* Bit Position 22	*/
	"BlockedTLP",			/* Bit Position 23	*/
	"AtomicOpBlocked",		/* Bit Position 24	*/
	"TLPBlockedErr",		/* Bit Position 25	*/
	"PoisonTLPBlocked",		/* Bit Position 26	*/
	"DMWrReqBlocked",		/* Bit Position 27	*/
	"IDECheck",			/* Bit Position 28	*/
	"MisIDETLP",			/* Bit Position 29	*/
	"PCRC_CHECK",			/* Bit Position 30	*/
	"TLPXlatBlocked",		/* Bit Position 31	*/
};

static const char *aer_agent_string[] = {
	"Receiver",
	"Requester",
	"Completer",
	"Transmitter",
	"Component",
	"",
};

#define aer_stats_dev_attr(name, stats_array, strings_array,		\
			   total_string, total_field)			\
	static ssize_t							\
	name##_show(struct device *dev, struct device_attribute *attr,	\
		     char *buf)						\
{									\
	unsigned int i;							\
	struct pci_dev *pdev = to_pci_dev(dev);				\
	u64 *stats = pdev->aer_info->stats_array;			\
	size_t len = 0;							\
									\
	for (i = 0; i < ARRAY_SIZE(pdev->aer_info->stats_array); i++) {	\
		if (strings_array[i])					\
			len += sysfs_emit_at(buf, len, "%s %llu\n",	\
					     strings_array[i],		\
					     stats[i]);			\
		else if (stats[i])					\
			len += sysfs_emit_at(buf, len,			\
					     #stats_array "_bit[%d] %llu\n",\
					     i, stats[i]);		\
	}								\
	len += sysfs_emit_at(buf, len, "TOTAL_%s %llu\n", total_string,	\
			     pdev->aer_info->total_field);		\
	return len;							\
}									\
static DEVICE_ATTR_RO(name)

aer_stats_dev_attr(aer_dev_correctable, dev_cor_errs,
		   aer_correctable_error_string, "ERR_COR",
		   dev_total_cor_errs);
aer_stats_dev_attr(aer_dev_fatal, dev_fatal_errs,
		   aer_uncorrectable_error_string, "ERR_FATAL",
		   dev_total_fatal_errs);
aer_stats_dev_attr(aer_dev_nonfatal, dev_nonfatal_errs,
		   aer_uncorrectable_error_string, "ERR_NONFATAL",
		   dev_total_nonfatal_errs);

#define aer_stats_rootport_attr(name, field)				\
	static ssize_t							\
	name##_show(struct device *dev, struct device_attribute *attr,	\
		     char *buf)						\
{									\
	struct pci_dev *pdev = to_pci_dev(dev);				\
	return sysfs_emit(buf, "%llu\n", pdev->aer_info->field);	\
}									\
static DEVICE_ATTR_RO(name)

aer_stats_rootport_attr(aer_rootport_total_err_cor,
			 rootport_total_cor_errs);
aer_stats_rootport_attr(aer_rootport_total_err_fatal,
			 rootport_total_fatal_errs);
aer_stats_rootport_attr(aer_rootport_total_err_nonfatal,
			 rootport_total_nonfatal_errs);

static struct attribute *aer_stats_attrs[] __ro_after_init = {
	&dev_attr_aer_dev_correctable.attr,
	&dev_attr_aer_dev_fatal.attr,
	&dev_attr_aer_dev_nonfatal.attr,
	&dev_attr_aer_rootport_total_err_cor.attr,
	&dev_attr_aer_rootport_total_err_fatal.attr,
	&dev_attr_aer_rootport_total_err_nonfatal.attr,
	NULL
};

static umode_t aer_stats_attrs_are_visible(struct kobject *kobj,
					   struct attribute *a, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct pci_dev *pdev = to_pci_dev(dev);

	if (!pdev->aer_info)
		return 0;

	if (a == &dev_attr_aer_rootport_total_err_cor.attr ||
	    a == &dev_attr_aer_rootport_total_err_fatal.attr ||
	    a == &dev_attr_aer_rootport_total_err_nonfatal.attr) {
		if ((pci_pcie_type(pdev) != PCI_EXP_TYPE_ROOT_PORT) &&
		    (pci_pcie_type(pdev) != PCI_EXP_TYPE_RC_EC))
			return 0;

		if (!pdev->aer_cap)
			return 0;
	}

	return a->mode;
}

const struct attribute_group aer_stats_attr_group = {
	.attrs  = aer_stats_attrs,
	.is_visible = aer_stats_attrs_are_visible,
};

/*
 * Ratelimit interval
 * <=0: disabled with ratelimit.interval = 0
 * >0: enabled with ratelimit.interval in ms
 */
#define aer_ratelimit_interval_attr(name, ratelimit)			\
	static ssize_t							\
	name##_show(struct device *dev, struct device_attribute *attr,	\
					 char *buf)			\
	{								\
		struct pci_dev *pdev = to_pci_dev(dev);			\
		unsigned long iv = pdev->aer_info->ratelimit.interval;	\
									\
		return sysfs_emit(buf, "%u\n", jiffies_to_msecs(iv));	\
	}								\
									\
	static ssize_t							\
	name##_store(struct device *dev, struct device_attribute *attr, \
		     const char *buf, size_t count) 			\
	{								\
		struct pci_dev *pdev = to_pci_dev(dev);			\
		int interval;						\
									\
		if (!capable(CAP_SYS_ADMIN))				\
			return -EPERM;					\
									\
		if (kstrtoint(buf, 0, &interval) < 0)			\
			return -EINVAL;					\
									\
		if (interval <= 0)					\
			interval = 0;					\
		else							\
			interval = msecs_to_jiffies(interval); 		\
									\
		pdev->aer_info->ratelimit.interval = interval;		\
									\
		return count;						\
	}								\
	static DEVICE_ATTR_RW(name);

#define aer_ratelimit_burst_attr(name, ratelimit)			\
	static ssize_t							\
	name##_show(struct device *dev, struct device_attribute *attr,	\
		    char *buf)						\
	{								\
		struct pci_dev *pdev = to_pci_dev(dev);			\
									\
		return sysfs_emit(buf, "%d\n",				\
				  pdev->aer_info->ratelimit.burst);	\
	}								\
									\
	static ssize_t							\
	name##_store(struct device *dev, struct device_attribute *attr,	\
		     const char *buf, size_t count)			\
	{								\
		struct pci_dev *pdev = to_pci_dev(dev);			\
		int burst;						\
									\
		if (!capable(CAP_SYS_ADMIN))				\
			return -EPERM;					\
									\
		if (kstrtoint(buf, 0, &burst) < 0)			\
			return -EINVAL;					\
									\
		if (burst < 0)						\
			burst = 0;					\
									\
		pdev->aer_info->ratelimit.burst = burst;		\
									\
		return count;						\
	}								\
	static DEVICE_ATTR_RW(name);

#define aer_ratelimit_attrs(name)					\
	aer_ratelimit_interval_attr(name##_ratelimit_interval_ms,	\
				    name##_ratelimit)			\
	aer_ratelimit_burst_attr(name##_ratelimit_burst,		\
				 name##_ratelimit)

aer_ratelimit_attrs(correctable)
aer_ratelimit_attrs(nonfatal)

static int aer_config_read_dword(struct pci_dev *pdev, int reg, u32 *val)
{
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (!pdev->aer_cap || !pdev->aer_info)
		return -ENODEV;

	if (pci_dev_is_disconnected(pdev))
		return -ENODEV;

	pci_config_pm_runtime_get(pdev);
	pci_cfg_access_lock(pdev);

	if (pci_dev_is_disconnected(pdev)) {
		ret = -ENODEV;
		goto unlock;
	}

	ret = pci_read_config_dword(pdev, pdev->aer_cap + reg, val);
	if (ret)
		ret = pcibios_err_to_errno(ret);
	else if (PCI_POSSIBLE_ERROR(*val))
		ret = -ENODEV;

unlock:
	pci_cfg_access_unlock(pdev);
	pci_config_pm_runtime_put(pdev);

	return ret;
}

/*
 * PCIe r7.0, sec 6.2.4.1.2 & sec 7.8.4.10 (Table 7-156): Root Error Status
 * latches RW1CS bits even while the corresponding Root Error Command enable
 * bit is 0.  W1C-clear stale latches for newly enabled classes before enabling
 * them so edge-triggered MSI/MSI-X interrupts are not silenced and ERR_SRC is
 * not left stale, without disturbing any already-enabled class, still-disabled
 * class, or SFW bits [10:9].
 *
 * Non-Fatal and Fatal errors share UNCOR_RCV, MULTI_UNCOR_RCV, and
 * FIRST_FATAL, so only clear uncorrectable latches when neither uncorrectable
 * class was previously enabled; if one sibling is already enabled, writing
 * shared uncorrectable status bits would race with hardware latching a live
 * sibling error and cause aer_irq() to drop the interrupt.  In that
 * half-enabled case, enabling the sibling transitions (enable & status) from
 * false to true per PCIe r7.0 sec 6.2.4.1.2 so aer_irq() drains any pending
 * latch atomically.
 */
static int aer_clear_stale_root_status_locked(struct pci_dev *pdev,
					      u32 old_cmd, u32 new_cmd)
{
	u32 uncor_mask = PCI_ERR_ROOT_CMD_NONFATAL_EN |
			 PCI_ERR_ROOT_CMD_FATAL_EN;
	u32 newly_enabled = (new_cmd & ~old_cmd) & ROOT_PORT_INTR_ON_MESG_MASK;
	u32 clear_cmd = 0;

	lockdep_assert_held(&pdev->aer_info->irq_lock);

	if (newly_enabled & PCI_ERR_ROOT_CMD_COR_EN)
		clear_cmd |= PCI_ERR_ROOT_CMD_COR_EN;

	if ((newly_enabled & uncor_mask) && !(old_cmd & uncor_mask))
		clear_cmd |= newly_enabled & uncor_mask;

	return aer_clear_root_status_for_cmd(pdev, clear_cmd);
}

static int aer_config_rmw_reg_locked(struct pci_dev *pdev, int reg,
				     enum pci_aer_save_idx save_idx,
				     u32 user_val, u32 rsvdp_mask,
				     u32 clear, u32 set, bool update_root_cmd)
{
	u32 val, readback, old_cmd = 0;
	int ret;

	lockdep_assert_held(&pdev->aer_info->lock);

	ret = pci_read_config_dword(pdev, pdev->aer_cap + reg, &val);
	if (ret)
		return pcibios_err_to_errno(ret);
	if (PCI_POSSIBLE_ERROR(val))
		return -ENODEV;

	/*
	 * Reject any attempt to set an RsvdP bit that is not already set in
	 * hardware, while allowing callers to either pass 0 for RsvdP bits or
	 * echo back the hardware RsvdP value during read-modify-write.
	 */
	if ((user_val & rsvdp_mask) & ~(val & rsvdp_mask))
		return -EINVAL;

	if (update_root_cmd) {
		ret = aer_clear_stale_root_status_locked(pdev, val, set);
		if (ret)
			return ret;

		old_cmd = pdev->aer_info->root_err_cmd &
			  ROOT_PORT_INTR_ON_MESG_MASK;
		WRITE_ONCE(pdev->aer_info->fast_cmd,
			   old_cmd | (set & ROOT_PORT_INTR_ON_MESG_MASK));
		/* Publish fast_cmd superset before enabling HW interrupts. */
		wmb();
	}

	val = (val & ~clear) | set;
	ret = pci_write_config_dword(pdev, pdev->aer_cap + reg, val);
	if (ret) {
		ret = pcibios_err_to_errno(ret);
		goto err_restore_fast_cmd;
	}

	/*
	 * Flush posted ECAM write and verify the device did not disconnect
	 * mid-update; commit the actual hardware value (capturing hardwired-0
	 * optional bits) to saved AER state.
	 */
	ret = pci_read_config_dword(pdev, pdev->aer_cap + reg, &readback);
	if (ret) {
		ret = pcibios_err_to_errno(ret);
		goto err_restore_fast_cmd;
	}
	if (PCI_POSSIBLE_ERROR(readback)) {
		ret = -ENODEV;
		goto err_restore_fast_cmd;
	}

	pci_aer_update_saved_reg_locked(pdev, save_idx, readback);
	if (update_root_cmd) {
		u32 committed = readback & ROOT_PORT_INTR_ON_MESG_MASK;

		pdev->aer_info->root_err_cmd = committed;
		/* Order ECAM readback before narrowing fast_cmd. */
		mb();
		WRITE_ONCE(pdev->aer_info->fast_cmd, committed);
	}

	return 0;

err_restore_fast_cmd:
	if (update_root_cmd) {
		/* Order ECAM access before restoring fast_cmd. */
		mb();
		WRITE_ONCE(pdev->aer_info->fast_cmd, old_cmd);
	}
	return ret;
}

static int aer_root_cmd_rmw_locked(struct pci_dev *pdev, u32 clear, u32 set)
{
	int ret;

	lockdep_assert_held(&pdev->aer_info->lock);

	spin_lock(&pdev->aer_info->irq_lock);
	if (!pdev->aer_info->aer_irq_bound) {
		ret = -ENODEV;
		goto unlock;
	}
	if (!pdev->aer_info->aer_irq_enabled) {
		pdev->aer_info->root_err_cmd =
			set & ROOT_PORT_INTR_ON_MESG_MASK;
		ret = 0;
		goto unlock;
	}

	ret = aer_config_rmw_reg_locked(pdev, PCI_ERR_ROOT_COMMAND,
					AER_SAVE_ROOT_COMMAND,
					0, 0, clear, set, true);
unlock:
	spin_unlock(&pdev->aer_info->irq_lock);
	return ret;
}

/*
 * Resume @pdev to D0 and pin it active for AER config writes.
 *
 * Fast path uses pm_runtime_resume_and_get().  If it returns -EACCES because
 * runtime PM is disabled (e.g. during the enumeration window between
 * pci_device_add(), which publishes sysfs and emits KOBJ_ADD, and
 * pci_bus_add_device(), which calls pm_runtime_enable(), where pci_pm_init()
 * has already powered @pdev to D0 and marked it RPM_ACTIVE while
 * last_status == RPM_INVALID), retry with RPM_TRANSPARENT, settle any
 * in-flight transition, handle a concurrent pm_runtime_enable(), and reject
 * devices that remain runtime-suspended while runtime PM is disabled.
 */
static int aer_pm_runtime_get_active(struct pci_dev *pdev)
{
	struct device *dev = &pdev->dev;
	int ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret != -EACCES)
		return ret;

	ret = pm_runtime_get_active(dev, RPM_TRANSPARENT);
	if (ret)
		return ret;

	pm_runtime_barrier(dev);
	ret = pm_runtime_resume(dev);
	if (ret >= 0)
		return 0;
	if (ret != -EACCES) {
		pm_runtime_put(dev);
		return ret;
	}

	if (pm_runtime_status_suspended(dev)) {
		pm_runtime_put(dev);
		return -EACCES;
	}

	return 0;
}

static int aer_config_rmw_dword(struct pci_dev *pdev, int reg,
				enum pci_aer_save_idx save_idx,
				u32 user_val, u32 rsvdp_mask,
				u32 clear, u32 set, bool update_root_cmd)
{
	unsigned long flags;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	ret = security_locked_down(LOCKDOWN_PCI_ACCESS);
	if (ret)
		return ret;

	if (!pdev->aer_cap || !pdev->aer_info)
		return -ENODEV;

	if (!pci_aer_available() || !pcie_aer_is_native(pdev) ||
	    pdev->is_virtfn)
		return -EACCES;

	if (pci_dev_is_disconnected(pdev))
		return -ENODEV;

	ret = aer_pm_runtime_get_active(pdev);
	if (ret)
		return ret;
	pci_cfg_access_lock(pdev);

	if (pci_dev_is_disconnected(pdev)) {
		ret = -ENODEV;
		goto unlock_cfg;
	}
	if (pdev->current_state == PCI_D3cold) {
		ret = -EACCES;
		goto unlock_cfg;
	}

	spin_lock_irqsave(&pdev->aer_info->lock, flags);
	if (update_root_cmd)
		ret = aer_root_cmd_rmw_locked(pdev, clear, set);
	else
		ret = aer_config_rmw_reg_locked(pdev, reg, save_idx,
						user_val, rsvdp_mask,
						clear, set, false);
	spin_unlock_irqrestore(&pdev->aer_info->lock, flags);

unlock_cfg:
	pci_cfg_access_unlock(pdev);
	pm_runtime_put(&pdev->dev);

	return ret;
}

static ssize_t uncorrectable_mask_show(struct device *dev,
				       struct device_attribute *attr,
				       char *buf)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	u32 val;
	int ret;

	ret = aer_config_read_dword(pdev, PCI_ERR_UNCOR_MASK, &val);
	if (ret)
		return ret;

	return sysfs_emit(buf, "0x%08x\n", val);
}

static ssize_t uncorrectable_mask_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	u32 val;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	ret = kstrtou32(buf, 16, &val);
	if (ret)
		return ret;

	/*
	 * PCIe r7.0, sec 7.8.4.3 (Table 7-149): Bit 0 (Undefined) must
	 * always be written as 1b while preserving RsvdP bits.
	 */
	ret = aer_config_rmw_dword(pdev, PCI_ERR_UNCOR_MASK,
				   AER_SAVE_UNCOR_MASK,
				   val, AER_UNCOR_RSVDP_MASK,
				   AER_UNCOR_VALID_MASK | PCI_ERR_UNC_UND,
				   (val & AER_UNCOR_VALID_MASK) |
				   PCI_ERR_UNC_UND, false);
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_ADMIN_RW(uncorrectable_mask);

static ssize_t uncorrectable_severity_show(struct device *dev,
					   struct device_attribute *attr,
					   char *buf)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	u32 val;
	int ret;

	ret = aer_config_read_dword(pdev, PCI_ERR_UNCOR_SEVER, &val);
	if (ret)
		return ret;

	return sysfs_emit(buf, "0x%08x\n", val);
}

static ssize_t uncorrectable_severity_store(struct device *dev,
					    struct device_attribute *attr,
					    const char *buf, size_t count)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	u32 val;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	ret = kstrtou32(buf, 16, &val);
	if (ret)
		return ret;

	ret = aer_config_rmw_dword(pdev, PCI_ERR_UNCOR_SEVER,
				   AER_SAVE_UNCOR_SEVER,
				   val, AER_UNCOR_RSVDP_MASK,
				   AER_UNCOR_VALID_MASK,
				   val & AER_UNCOR_VALID_MASK, false);
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_ADMIN_RW(uncorrectable_severity);

static ssize_t correctable_mask_show(struct device *dev,
				     struct device_attribute *attr,
				     char *buf)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	u32 val;
	int ret;

	ret = aer_config_read_dword(pdev, PCI_ERR_COR_MASK, &val);
	if (ret)
		return ret;

	return sysfs_emit(buf, "0x%08x\n", val);
}

static ssize_t correctable_mask_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	u32 val;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	ret = kstrtou32(buf, 16, &val);
	if (ret)
		return ret;

	ret = aer_config_rmw_dword(pdev, PCI_ERR_COR_MASK,
				   AER_SAVE_COR_MASK,
				   val, AER_COR_RSVDP_MASK,
				   AER_COR_VALID_MASK,
				   val & AER_COR_VALID_MASK, false);
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_ADMIN_RW(correctable_mask);

static ssize_t ecrc_gen_enable_show(struct device *dev,
				    struct device_attribute *attr,
				    char *buf)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	u32 val;
	int ret;

	ret = aer_config_read_dword(pdev, PCI_ERR_CAP, &val);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%u\n", !!(val & PCI_ERR_CAP_ECRC_GENE));
}

static ssize_t ecrc_gen_enable_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	bool enable;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	if (!pdev->aer_cap || !pdev->aer_info)
		return -ENODEV;

	if (!pdev->aer_info->ecrc_gen_cap)
		return -EOPNOTSUPP;

	ret = aer_config_rmw_dword(pdev, PCI_ERR_CAP, AER_SAVE_CAP,
				   0, 0, PCI_ERR_CAP_ECRC_GENE,
				   enable ? PCI_ERR_CAP_ECRC_GENE : 0, false);
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_ADMIN_RW(ecrc_gen_enable);

static ssize_t ecrc_check_enable_show(struct device *dev,
				      struct device_attribute *attr,
				      char *buf)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	u32 val;
	int ret;

	ret = aer_config_read_dword(pdev, PCI_ERR_CAP, &val);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%u\n", !!(val & PCI_ERR_CAP_ECRC_CHKE));
}

static ssize_t ecrc_check_enable_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	bool enable;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	if (!pdev->aer_cap || !pdev->aer_info)
		return -ENODEV;

	if (!pdev->aer_info->ecrc_chk_cap)
		return -EOPNOTSUPP;

	ret = aer_config_rmw_dword(pdev, PCI_ERR_CAP, AER_SAVE_CAP,
				   0, 0, PCI_ERR_CAP_ECRC_CHKE,
				   enable ? PCI_ERR_CAP_ECRC_CHKE : 0, false);
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_ADMIN_RW(ecrc_check_enable);

static ssize_t root_error_command_show(struct device *dev,
				       struct device_attribute *attr,
				       char *buf)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	u32 val;
	int ret;

	if (!pcie_cap_has_rtctl(pdev))
		return -EOPNOTSUPP;

	ret = aer_config_read_dword(pdev, PCI_ERR_ROOT_COMMAND, &val);
	if (ret)
		return ret;

	return sysfs_emit(buf, "0x%x\n", val & ROOT_PORT_INTR_ON_MESG_MASK);
}

static ssize_t root_error_command_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	u32 val;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (!pcie_cap_has_rtctl(pdev))
		return -EOPNOTSUPP;

	ret = kstrtou32(buf, 16, &val);
	if (ret)
		return ret;

	if (val & ~ROOT_PORT_INTR_ON_MESG_MASK)
		return -EINVAL;

	/*
	 * Preserve bits [31:3] including PCIe r7.0 RC ECS SFW handling bits
	 * [5:3] and SFW Handling Source ID [31:16] (sec 7.8.4.9, Table 7-155).
	 */
	ret = aer_config_rmw_dword(pdev, PCI_ERR_ROOT_COMMAND,
				   AER_SAVE_ROOT_COMMAND,
				   0, 0, ROOT_PORT_INTR_ON_MESG_MASK,
				   val, true);
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_ADMIN_RW(root_error_command);

static struct attribute *aer_attrs[] = {
	&dev_attr_correctable_ratelimit_interval_ms.attr,
	&dev_attr_correctable_ratelimit_burst.attr,
	&dev_attr_nonfatal_ratelimit_interval_ms.attr,
	&dev_attr_nonfatal_ratelimit_burst.attr,
	&dev_attr_uncorrectable_mask.attr,
	&dev_attr_uncorrectable_severity.attr,
	&dev_attr_correctable_mask.attr,
	&dev_attr_ecrc_gen_enable.attr,
	&dev_attr_ecrc_check_enable.attr,
	&dev_attr_root_error_command.attr,
	NULL
};

static bool aer_group_visible(struct kobject *kobj)
{
	struct pci_dev *pdev = to_pci_dev(kobj_to_dev(kobj));

	return !!pdev->aer_info;
}

static umode_t aer_attr_visible(struct kobject *kobj,
				struct attribute *a, int n)
{
	struct pci_dev *pdev = to_pci_dev(kobj_to_dev(kobj));

	if (a == &dev_attr_correctable_ratelimit_interval_ms.attr ||
	    a == &dev_attr_correctable_ratelimit_burst.attr ||
	    a == &dev_attr_nonfatal_ratelimit_interval_ms.attr ||
	    a == &dev_attr_nonfatal_ratelimit_burst.attr)
		return a->mode;

	if (!pdev->aer_cap || !pdev->aer_info)
		return 0;

	/*
	 * PCIe r7.0, sec 7.8.4.7 (Table 7-153): ECRC Generation Enable and
	 * ECRC Check Enable are VF RsvdP (governed by the associated PF).
	 */
	if (a == &dev_attr_ecrc_gen_enable.attr &&
	    (!pdev->aer_info->ecrc_gen_cap || pdev->is_virtfn))
		return 0;

	if (a == &dev_attr_ecrc_check_enable.attr &&
	    (!pdev->aer_info->ecrc_chk_cap || pdev->is_virtfn))
		return 0;

	if (a == &dev_attr_root_error_command.attr && !pcie_cap_has_rtctl(pdev))
		return 0;

	if (!pci_aer_available() || !pcie_aer_is_native(pdev) ||
	    pdev->is_virtfn)
		return a->mode & 0400;

	return a->mode;
}

DEFINE_SYSFS_GROUP_VISIBLE(aer);

const struct attribute_group aer_attr_group = {
	.name = "aer",
	.attrs = aer_attrs,
	.is_visible = SYSFS_GROUP_VISIBLE(aer),
};

static void pci_dev_aer_stats_incr(struct pci_dev *pdev,
				   struct aer_err_info *info)
{
	unsigned long status = info->status & ~info->mask;
	int i, max = -1;
	u64 *counter = NULL;
	struct aer_info *aer_info = pdev->aer_info;

	if (!aer_info)
		return;

	switch (info->severity) {
	case AER_CORRECTABLE:
		aer_info->dev_total_cor_errs++;
		counter = &aer_info->dev_cor_errs[0];
		max = AER_MAX_TYPEOF_COR_ERRS;
		break;
	case AER_NONFATAL:
		aer_info->dev_total_nonfatal_errs++;
		hwerr_log_error_type(HWERR_RECOV_PCI);
		counter = &aer_info->dev_nonfatal_errs[0];
		max = AER_MAX_TYPEOF_UNCOR_ERRS;
		break;
	case AER_FATAL:
		aer_info->dev_total_fatal_errs++;
		counter = &aer_info->dev_fatal_errs[0];
		max = AER_MAX_TYPEOF_UNCOR_ERRS;
		break;
	}

	for_each_set_bit(i, &status, max)
		counter[i]++;
}

static void pci_rootport_aer_stats_incr(struct pci_dev *pdev,
				 struct aer_err_source *e_src)
{
	struct aer_info *aer_info = pdev->aer_info;

	if (!aer_info)
		return;

	if (e_src->status & PCI_ERR_ROOT_COR_RCV)
		aer_info->rootport_total_cor_errs++;

	if (e_src->status & PCI_ERR_ROOT_UNCOR_RCV) {
		if (e_src->status & PCI_ERR_ROOT_FATAL_RCV)
			aer_info->rootport_total_fatal_errs++;
		else
			aer_info->rootport_total_nonfatal_errs++;
	}
}

static int aer_ratelimit(struct pci_dev *dev, unsigned int severity)
{
	if (!dev->aer_info)
		return 1;

	switch (severity) {
	case AER_NONFATAL:
		return __ratelimit(&dev->aer_info->nonfatal_ratelimit);
	case AER_CORRECTABLE:
		return __ratelimit(&dev->aer_info->correctable_ratelimit);
	default:
		return 1;	/* Don't ratelimit fatal errors */
	}
}

static u32 aer_compute_anfe_status(u16 devsta, u32 uncor_status,
				   u32 uncor_mask, u32 uncor_severity)
{
	u32 anfe_status;

	/*
	 * Uncorrectable Errors must be unmasked and have Non-Fatal severity
	 * to qualify as Advisory Non-Fatal Errors (PCIe r7.0 sec 6.2.4.3).
	 */
	uncor_status &= ~uncor_mask & ~uncor_severity;

	/* Some Non-Fatal Errors are always Advisory (PCIe r7.0 sec 6.2.7). */
	anfe_status = uncor_status & AER_ANFE;

	/*
	 * Others may be Advisory at the discretion of the detecting agent.
	 * That's impossible to discern if the agent signaled ERR_NONFATAL
	 * in addition to ERR_COR.  Assume none are Advisory in that case
	 * to ensure that the Uncorrectable Error code path is taken.
	 */
	if (!(devsta & PCI_EXP_DEVSTA_NFED))
		anfe_status |= uncor_status & AER_POSSIBLE_ANFE;

	return anfe_status;
}

static u32 aer_get_anfe_status(struct pci_dev *dev)
{
	u32 uncor_status, uncor_mask, uncor_severity;
	u16 devsta, aer = dev->aer_cap;

	pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_STATUS, &uncor_status);
	pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_MASK, &uncor_mask);
	pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_SEVER, &uncor_severity);
	pcie_capability_read_word(dev, PCI_EXP_DEVSTA, &devsta);

	return aer_compute_anfe_status(devsta, uncor_status, uncor_mask,
				       uncor_severity);
}

static bool tlp_header_logged(u32 status, u32 capctl)
{
	/* Errors for which a header is always logged (PCIe r7.0 sec 6.2.7) */
	if (status & AER_LOG_TLP_MASKS)
		return true;

	/* Completion Timeout header is only logged on capable devices */
	if (status & PCI_ERR_UNC_COMP_TIME &&
	    capctl & PCI_ERR_CAP_COMP_TIME_LOG)
		return true;

	return false;
}

static void __aer_print_error(struct pci_dev *dev, struct aer_err_info *info)
{
	const char **strings;
	unsigned long status = info->status & ~info->mask;
	const char *errmsg, *agent, *layer;
	const char *level = info->level;
	int i;

	if (info->severity == AER_CORRECTABLE)
		strings = aer_correctable_error_string;
	else
		strings = aer_uncorrectable_error_string;

	for_each_set_bit(i, &status, 32) {
		errmsg = strings[i];
		agent = aer_agent_string[AER_GET_AGENT(info->severity, BIT(i))];
		layer = aer_error_layer[AER_GET_LAYER_ERROR(info->severity,
								       BIT(i))];
		if (!errmsg) {
			errmsg = "Unknown Error Bit";
			agent = "";
			layer = "";
		}

		aer_printk(level, dev, "  [%2d] %-17s | %-11s | %-17s%s\n",
			   i, errmsg, agent, layer,
			   info->severity != AER_CORRECTABLE &&
				info->first_error == i ? " (First)" : "");
	}
}

static void aer_print_source(struct pci_dev *dev, struct aer_err_info *info,
			     bool found)
{
	u16 source = info->id;

	pci_info(dev, "%s%s Error message%s from %04x:%02x:%02x.%d%s%s\n",
		 info->multi_error_valid ? "Multiple " : "",
		 aer_error_severity_string[info->severity],
		 info->multi_error_valid ? "s received, first one" : " received",
		 pci_domain_nr(dev->bus), PCI_BUS_NUM(source),
		 PCI_SLOT(source), PCI_FUNC(source),
		 info->id_valid ? "" : " (invalid source)",
		 found ? "" : " (no details found)");
}

void aer_print_error(struct aer_err_info *info, int i)
{
	struct pci_dev *dev;
	const char *level = info->level;
	const char *bus_type = aer_err_bus(info);

	if (WARN_ON_ONCE(i >= AER_MAX_MULTI_ERR_DEVICES))
		return;

	dev = info->dev[i];

	pci_dev_aer_stats_incr(dev, info);
	trace_aer_event(pci_name(dev), (info->status & ~info->mask),
			info->severity, info->tlp_header_valid &&
			info->severity != AER_CORRECTABLE, &info->tlp,
			bus_type);

	/*
	 * For Advisory Non-Fatal Errors, record statistics and tracing
	 * even if ratelimited
	 */
	if (!info->ratelimit_print[i])
		goto anfe;

	aer_printk(level, dev, "%s Bus Error: severity=%s%s\n",
		   bus_type, aer_error_severity_string[info->severity],
		   info->status ? "" : " (no details available)");

	if (!info->status)
		return;

	aer_printk(level, dev, "  device [%04x:%04x] error status/mask=%08x/%08x\n",
		   dev->vendor, dev->device, info->status, info->mask);

	__aer_print_error(dev, info);

	if (info->tlp_header_valid && info->severity != AER_CORRECTABLE)
		pcie_print_tlp_log(dev, &info->tlp, level, dev_fmt("  "));

anfe:
	/* Recursive invocation for Advisory Non-Fatal Errors */
	if (info->anfe_status && info->severity == AER_CORRECTABLE) {
		info->severity = AER_NONFATAL;
		info->status = info->anfe_status;
		info->mask = 0;

		aer_print_error(info, i);

		info->severity = AER_CORRECTABLE;
	}
}

#ifdef CONFIG_ACPI_APEI_PCIEAER
int cper_severity_to_aer(int cper_severity)
{
	switch (cper_severity) {
	case CPER_SEV_RECOVERABLE:
		return AER_NONFATAL;
	case CPER_SEV_FATAL:
		return AER_FATAL;
	default:
		return AER_CORRECTABLE;
	}
}
EXPORT_SYMBOL_GPL(cper_severity_to_aer);
#endif

static void __pci_print_aer(struct pci_dev *dev, int aer_severity,
			    struct aer_capability_regs *aer,
			    bool ratelimit_print, const char *level)
{
	const char *bus_type, *sev;
	int tlp_header_valid = 0;
	u32 status, mask;
	struct aer_err_info info = {
		.level = level,
		.severity = aer_severity,
		.first_error = PCI_ERR_CAP_FEP(aer->cap_control),
	};

	if (aer_severity == AER_CORRECTABLE) {
		status = aer->cor_status;
		mask = aer->cor_mask;
		sev = "cor";
	} else {
		status = aer->uncor_status;
		mask = aer->uncor_mask;
		sev = "uncor";
		tlp_header_valid = tlp_header_logged(status & ~mask,
						     aer->cap_control);
	}

	info.status = status;
	info.mask = mask;
	info.is_cxl = pcie_is_cxl(dev);

	bus_type = aer_err_bus(&info);

	pci_dev_aer_stats_incr(dev, &info);
	trace_aer_event(pci_name(dev), (status & ~mask), aer_severity,
			tlp_header_valid, &aer->header_log, bus_type);

	/*
	 * For Advisory Non-Fatal Errors, record statistics and tracing
	 * even if ratelimited
	 */
	if (!ratelimit_print)
		goto anfe;

	aer_printk(info.level, dev,
		   "aer_%s_status: 0x%08x, aer_%s_mask: 0x%08x\n",
		   sev, status, sev, mask);
	__aer_print_error(dev, &info);

	if (aer_severity != AER_CORRECTABLE)
		aer_printk(info.level, dev, "aer_uncor_severity: 0x%08x\n",
			   aer->uncor_severity);

	if (tlp_header_valid)
		pcie_print_tlp_log(dev, &aer->header_log, info.level,
				   dev_fmt("  "));

anfe:
	/* Recursive invocation for Advisory Non-Fatal Errors */
	if (aer_severity == AER_CORRECTABLE &&
	    info.status & ~info.mask & PCI_ERR_COR_ADV_NFAT) {
		u32 anfe_status = aer_compute_anfe_status(PCI_EXP_DEVSTA_CED,
							  aer->uncor_status,
							  aer->uncor_mask,
							  aer->uncor_severity);
		if (anfe_status) {
			aer->uncor_status = anfe_status;
			aer->uncor_mask = 0;
			__pci_print_aer(dev, AER_NONFATAL, aer,
					ratelimit_print, level);
		}
	}
}

void pci_print_aer(struct pci_dev *dev, int aer_severity,
		   struct aer_capability_regs *aer)
{
	/*
	 * Precalculate ratelimit counter and log level so that Advisory
	 * Non-Fatal Errors are treated like the accompanying Correctable Error
	 */
	bool ratelimit_print = aer_ratelimit(dev, aer_severity);
	const char *level = aer_severity == AER_CORRECTABLE ? KERN_WARNING
							    : KERN_ERR;

	__pci_print_aer(dev, aer_severity, aer, ratelimit_print, level);
}
EXPORT_SYMBOL_GPL(pci_print_aer);

/**
 * add_error_device - list device to be handled
 * @e_info: pointer to error info
 * @dev: pointer to pci_dev to be added
 */
static int add_error_device(struct aer_err_info *e_info, struct pci_dev *dev)
{
	int i = e_info->error_dev_num;

	if (i >= AER_MAX_MULTI_ERR_DEVICES)
		return -ENOSPC;

	e_info->dev[i] = pci_dev_get(dev);
	e_info->error_dev_num++;

	/*
	 * Ratelimit AER log messages.  "dev" is either the source
	 * identified by the root's Error Source ID or it has an unmasked
	 * error logged in its own AER Capability.  Messages are emitted
	 * when "ratelimit_print[i]" is non-zero.  If we will print detail
	 * for a downstream device, make sure we print the Error Source ID
	 * from the root as well.
	 */
	if (aer_ratelimit(dev, e_info->severity)) {
		e_info->ratelimit_print[i] = 1;
		e_info->root_ratelimit_print = 1;
	}
	return 0;
}

static bool source_id_valid(struct pci_dev *root, u16 id)
{
	/* The Root Port or RCEC can itself be a valid Error Source */
	if (pci_dev_id(root) == id)
		return true;

	/* For RCECs, @id shall be in range of its associated buses/devices */
	if (pci_pcie_type(root) == PCI_EXP_TYPE_RC_EC)
		return pci_rcec_associated(root, id);

	/* For Root Ports, @id shall be in range of its subordinate buses */
	if (!root->subordinate)
		return false;

	return root->subordinate->busn_res.start <= PCI_BUS_NUM(id) &&
	       PCI_BUS_NUM(id) <= root->subordinate->busn_res.end;
}

static u32 aer_filter_uncor_severity(struct pci_dev *dev,
				     const struct aer_err_info *info,
				     u32 unmasked)
{
	u32 sever;

	if (!info->filter_uncor_severity || !unmasked)
		return unmasked;

	if (pci_read_config_dword(dev, dev->aer_cap + PCI_ERR_UNCOR_SEVER,
				  &sever) ||
	    PCI_POSSIBLE_ERROR(sever))
		return 0;

	return info->severity == AER_FATAL ? (unmasked & sever) :
					     (unmasked & ~sever);
}

/**
 * is_error_source - check whether the device is source of reported error
 * @dev: pointer to pci_dev to be checked
 * @e_info: pointer to reported error info
 */
static bool is_error_source(struct pci_dev *dev, struct aer_err_info *e_info)
{
	int aer = dev->aer_cap;
	u32 status, mask;
	u16 reg16;

	/* Some Root Ports report an invalid Error Source ID */
	if (e_info->id_valid &&
	    !(dev->bus->bus_flags & PCI_BUS_FLAGS_NO_AERSID)) {
		/* Device ID match? */
		if (e_info->id == pci_dev_id(dev))
			return true;

		/* Continue ID comparing if there is no multiple error */
		if (!e_info->multi_error_valid)
			return false;
	}

	/*
	 * When either
	 *      1) Error Source ID register is invalid;
	 *      2) bus flag PCI_BUS_FLAGS_NO_AERSID is set
	 *      3) There are multiple errors and prior ID comparing fails;
	 * We check AER status registers to find possible reporter.
	 */

	/* Check if AER is enabled */
	pcie_capability_read_word(dev, PCI_EXP_DEVCTL, &reg16);
	if (!(reg16 & PCI_EXP_AER_FLAGS))
		return false;

	if (!aer) {
		pcie_capability_read_word(dev, PCI_EXP_DEVSTA, &reg16);
		return reg16 & severity2devsta[e_info->severity] &&
		       !PCI_POSSIBLE_ERROR(reg16);
	}

	/* Check if error is recorded */
	if (e_info->severity == AER_CORRECTABLE) {
		pci_read_config_dword(dev, aer + PCI_ERR_COR_STATUS, &status);
		pci_read_config_dword(dev, aer + PCI_ERR_COR_MASK, &mask);
		if (PCI_POSSIBLE_ERROR(status) || PCI_POSSIBLE_ERROR(mask))
			return false;
		if (status & ~mask)
			return true;
	} else {
		pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_STATUS, &status);
		pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_MASK, &mask);
		if (PCI_POSSIBLE_ERROR(status) || PCI_POSSIBLE_ERROR(mask))
			return false;
		if (aer_filter_uncor_severity(dev, e_info, status & ~mask))
			return true;
	}

	return false;
}

static int find_device_iter(struct pci_dev *dev, void *data)
{
	struct aer_err_info *e_info = (struct aer_err_info *)data;

	if (is_error_source(dev, e_info)) {
		/* List this device */
		if (add_error_device(e_info, dev)) {
			/* We cannot handle more... Stop iteration */
			pci_err(dev, "Exceeded max supported (%d) devices with errors logged\n",
				AER_MAX_MULTI_ERR_DEVICES);
			return 1;
		}

		/* If there is only a single error, stop iteration */
		if (!e_info->multi_error_valid)
			return 1;
	}
	return 0;
}

/**
 * find_source_device - search through device hierarchy for source device
 * @parent: pointer to Root Port pci_dev data structure
 * @e_info: including detailed error information such as ID
 *
 * Return: true if found.
 *
 * Invoked by DPC when error is detected at the Root Port.
 * Callers must set id, id_valid, severity, and multi_error_valid fields of
 * struct aer_err_info pointed by @e_info properly.  This function must fill
 * e_info->error_dev_num and e_info->dev[], based on the given information.
 */
static bool find_source_device(struct pci_dev *parent,
			       struct aer_err_info *e_info)
{
	struct pci_dev *dev = parent;
	int result;

	/* Must reset in this function */
	e_info->error_dev_num = 0;

	/* Is Root Port an agent that sends error message? */
	result = find_device_iter(dev, e_info);
	if (result)
		return true;

	if (pci_pcie_type(parent) == PCI_EXP_TYPE_RC_EC)
		pcie_walk_rcec(parent, find_device_iter, e_info);
	else if (parent->subordinate)
		pci_walk_bus(parent->subordinate, find_device_iter, e_info);

	if (!e_info->error_dev_num)
		return false;
	return true;
}

static void __pci_aer_unmask_internal_errors(struct pci_dev *dev)
{
	int aer = dev->aer_cap;
	u32 mask, readback;

	if (dev->aer_info)
		lockdep_assert_held(&dev->aer_info->lock);

	if (!pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_MASK, &mask) &&
	    !PCI_POSSIBLE_ERROR(mask)) {
		mask = (mask & ~PCI_ERR_UNC_INTN) | PCI_ERR_UNC_UND;
		if (!pci_write_config_dword(dev, aer + PCI_ERR_UNCOR_MASK,
					    mask) &&
		    !pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_MASK,
					   &readback) &&
		    !PCI_POSSIBLE_ERROR(readback) && dev->aer_info)
			pci_aer_update_saved_reg_locked(dev,
							AER_SAVE_UNCOR_MASK,
							readback);
	}

	if (!pci_read_config_dword(dev, aer + PCI_ERR_COR_MASK, &mask) &&
	    !PCI_POSSIBLE_ERROR(mask)) {
		mask &= ~PCI_ERR_COR_INTERNAL;
		if (!pci_write_config_dword(dev, aer + PCI_ERR_COR_MASK,
					    mask) &&
		    !pci_read_config_dword(dev, aer + PCI_ERR_COR_MASK,
					   &readback) &&
		    !PCI_POSSIBLE_ERROR(readback) && dev->aer_info)
			pci_aer_update_saved_reg_locked(dev, AER_SAVE_COR_MASK,
							readback);
	}
}

/**
 * pci_aer_unmask_internal_errors - unmask internal errors
 * @dev: pointer to the pci_dev data structure
 *
 * Unmask internal errors in the Uncorrectable and Correctable Error
 * Mask registers.
 *
 * Note: AER must be enabled and supported by the device which must be
 * checked in advance, e.g. with dev->aer_cap && pcie_aer_is_native(dev).
 */
void pci_aer_unmask_internal_errors(struct pci_dev *dev)
{
	pci_cfg_access_lock(dev);
	if (pci_dev_is_disconnected(dev))
		goto unlock;

	if (dev->aer_info) {
		unsigned long flags;

		spin_lock_irqsave(&dev->aer_info->lock, flags);
		__pci_aer_unmask_internal_errors(dev);
		spin_unlock_irqrestore(&dev->aer_info->lock, flags);
	} else {
		__pci_aer_unmask_internal_errors(dev);
	}

unlock:
	pci_cfg_access_unlock(dev);
}

static void __pci_aer_mask_cor_error(struct pci_dev *dev, u32 bits)
{
	int aer = dev->aer_cap;
	u32 mask, readback;

	if (dev->aer_info)
		lockdep_assert_held(&dev->aer_info->lock);

	if (pci_read_config_dword(dev, aer + PCI_ERR_COR_MASK, &mask) ||
	    PCI_POSSIBLE_ERROR(mask))
		return;

	mask |= bits;
	if (!pci_write_config_dword(dev, aer + PCI_ERR_COR_MASK, mask) &&
	    !pci_read_config_dword(dev, aer + PCI_ERR_COR_MASK, &readback) &&
	    !PCI_POSSIBLE_ERROR(readback) && dev->aer_info)
		pci_aer_update_saved_reg_locked(dev, AER_SAVE_COR_MASK,
						readback);
}

/**
 * pci_aer_mask_cor_error - mask correctable AER error bits
 * @dev: pointer to the pci_dev data structure
 * @bits: PCI_ERR_COR_* mask bits to set in PCI_ERR_COR_MASK
 *
 * Set @bits in @dev's AER Correctable Error Mask register while serializing
 * with AER sysfs writers and updating the saved AER capability state so the
 * masked bits persist across reset and suspend/resume.
 */
void pci_aer_mask_cor_error(struct pci_dev *dev, u32 bits)
{
	if (!dev->aer_cap || pci_dev_is_disconnected(dev))
		return;

	if (aer_pm_runtime_get_active(dev))
		return;
	pci_cfg_access_lock(dev);
	if (pci_dev_is_disconnected(dev) || dev->current_state == PCI_D3cold)
		goto unlock;

	if (dev->aer_info) {
		unsigned long flags;

		spin_lock_irqsave(&dev->aer_info->lock, flags);
		__pci_aer_mask_cor_error(dev, bits);
		spin_unlock_irqrestore(&dev->aer_info->lock, flags);
	} else {
		__pci_aer_mask_cor_error(dev, bits);
	}

unlock:
	pci_cfg_access_unlock(dev);
	pm_runtime_put(&dev->dev);
}

/*
 * Internal errors are too device-specific to enable generally, however for CXL
 * their behavior is standardized for conveying CXL protocol errors.
 */
EXPORT_SYMBOL_FOR_MODULES(pci_aer_unmask_internal_errors, "cxl_core");

#ifdef CONFIG_CXL_RAS
bool is_aer_internal_error(struct aer_err_info *info)
{
	if (info->severity == AER_CORRECTABLE)
		return info->status & PCI_ERR_COR_INTERNAL;

	return info->status & PCI_ERR_UNC_INTN;
}
#endif

static void pcie_clear_device_status_sev(struct pci_dev *dev, u8 severity,
					 u32 uncor_status)
{
	u16 devsta = severity2devsta[severity];

	if (uncor_status & PCI_ERR_UNC_UNSUP)
		devsta |= PCI_EXP_DEVSTA_URD;

	pcie_capability_write_word(dev, PCI_EXP_DEVSTA, devsta);
}

/**
 * pci_aer_handle_error - handle logging error into an event log
 * @dev: pointer to pci_dev data structure of error source device
 * @info: comprehensive error information
 *
 * Invoked when an error being detected by Root Port.
 */
static void pci_aer_handle_error(struct pci_dev *dev, struct aer_err_info *info)
{
	int aer = dev->aer_cap;

	if (info->severity == AER_CORRECTABLE) {
		/*
		 * Correctable error does not need software intervention.
		 * No need to go through error recovery process.
		 */
		if (aer) {
			pci_write_config_dword(dev, aer + PCI_ERR_COR_STATUS,
					info->status);
			if (info->anfe_status)
				pci_write_config_dword(dev,
					aer + PCI_ERR_UNCOR_STATUS,
					info->anfe_status);
		}
		if (pcie_aer_is_native(dev)) {
			struct pci_driver *pdrv = dev->driver;

			if (pdrv && pdrv->err_handler &&
			    pdrv->err_handler->cor_error_detected)
				pdrv->err_handler->cor_error_detected(dev);
			pcie_clear_device_status_sev(dev, AER_CORRECTABLE,
						     info->anfe_status);
		}
	} else if (info->severity == AER_NONFATAL)
		pcie_do_recovery(dev, pci_channel_io_normal, aer_root_reset);
	else if (info->severity == AER_FATAL)
		pcie_do_recovery(dev, pci_channel_io_frozen, aer_root_reset);
}

static void handle_error_source(struct pci_dev *dev, struct aer_err_info *info)
{
	cxl_rch_handle_error(dev, info);
	pci_aer_handle_error(dev, info);
}

#ifdef CONFIG_ACPI_APEI_PCIEAER

#define AER_RECOVER_RING_SIZE		16

struct aer_recover_entry {
	u8	bus;
	u8	devfn;
	u16	domain;
	int	severity;
	struct aer_capability_regs *regs;
};

static DEFINE_KFIFO(aer_recover_ring, struct aer_recover_entry,
		    AER_RECOVER_RING_SIZE);

static void aer_recover_work_func(struct work_struct *work)
{
	struct aer_capability_regs *regs;
	struct aer_recover_entry entry;
	struct pci_dev *pdev;
	u32 err;

	while (kfifo_get(&aer_recover_ring, &entry)) {
		pdev = pci_get_domain_bus_and_slot(entry.domain, entry.bus,
						   entry.devfn);
		if (!pdev)
			pr_err_ratelimited("%04x:%02x:%02x.%x: no pci_dev found\n",
					   entry.domain, entry.bus,
					   PCI_SLOT(entry.devfn),
					   PCI_FUNC(entry.devfn));
		else
			pci_print_aer(pdev, entry.severity, entry.regs);

		regs = entry.regs;
		if (entry.severity == AER_CORRECTABLE)
			err = regs->cor_status & ~regs->cor_mask;
		else
			err = regs->uncor_status & ~regs->uncor_mask;

		/*
		 * Memory for aer_capability_regs(entry.regs) is being
		 * allocated from the ghes_estatus_pool to protect it from
		 * overwriting when multiple sections are present in the
		 * error status. Thus free the same after processing the
		 * data.
		 */
		ghes_estatus_pool_region_free((unsigned long)entry.regs,
					    sizeof(struct aer_capability_regs));

		if (!pdev)
			continue;

		if (err) {
			if (entry.severity == AER_NONFATAL)
				pcie_do_recovery(pdev, pci_channel_io_normal,
						 aer_root_reset);
			else if (entry.severity == AER_FATAL)
				pcie_do_recovery(pdev, pci_channel_io_frozen,
						 aer_root_reset);
		}
		pci_dev_put(pdev);
	}
}

/*
 * Mutual exclusion for writers of aer_recover_ring, reader side don't
 * need lock, because there is only one reader and lock is not needed
 * between reader and writer.
 */
static DEFINE_SPINLOCK(aer_recover_ring_lock);
static DECLARE_WORK(aer_recover_work, aer_recover_work_func);

/**
 * aer_recover_queue - queue an AER error record reported by firmware
 * @domain: PCI domain (segment) of the device that reported the error
 * @bus: bus number of the device that reported the error
 * @devfn: encoded device and function number, as returned by PCI_DEVFN()
 * @severity: AER_CORRECTABLE, AER_NONFATAL or AER_FATAL
 * @aer_regs: snapshot of the device's AER Capability registers
 *
 * Queue an error record received from firmware through APEI GHES.  The
 * record is processed later from a workqueue, which logs the error and,
 * for uncorrectable errors, attempts recovery of the device.
 *
 * Takes ownership of @aer_regs, which must have been allocated from
 * ghes_estatus_pool with a size of sizeof(struct aer_capability_regs).
 * The buffer is freed with ghes_estatus_pool_region_free() by the work
 * item that processes the record, or immediately if the queue is full.
 * The caller must not access or free @aer_regs after this call.
 */
void aer_recover_queue(int domain, unsigned int bus, unsigned int devfn,
		       int severity, struct aer_capability_regs *aer_regs)
{
	struct aer_recover_entry entry = {
		.bus		= bus,
		.devfn		= devfn,
		.domain		= domain,
		.severity	= severity,
		.regs		= aer_regs,
	};

	if (kfifo_in_spinlocked(&aer_recover_ring, &entry, 1,
				 &aer_recover_ring_lock)) {
		schedule_work(&aer_recover_work);
	} else {
		pr_err("buffer overflow in recovery for %04x:%02x:%02x.%x\n",
		       domain, bus, PCI_SLOT(devfn), PCI_FUNC(devfn));
		ghes_estatus_pool_region_free((unsigned long)aer_regs,
					      sizeof(struct aer_capability_regs));
	}
}
EXPORT_SYMBOL_GPL(aer_recover_queue);
#endif

static void aer_get_uncor_info(struct pci_dev *dev, struct aer_err_info *info,
			       u32 status)
{
	u16 aer = dev->aer_cap;
	u32 aercc;

	/* Get First Error Pointer */
	pci_read_config_dword(dev, aer + PCI_ERR_CAP, &aercc);
	info->first_error = PCI_ERR_CAP_FEP(aercc);

	/* Get TLP Prefix/Header Log */
	if (tlp_header_logged(status, aercc)) {
		info->tlp_header_valid = 1;
		pcie_read_tlp_log(dev, aer + PCI_ERR_HEADER_LOG,
				  aer + PCI_ERR_PREFIX_LOG,
				  aer_tlp_log_len(dev, aercc),
				  aercc & PCI_ERR_CAP_TLP_LOG_FLIT,
				  &info->tlp);
	}
}

/**
 * aer_get_device_error_info - read error status from dev and store it to info
 * @info: pointer to structure to store the error record
 * @i: index into info->dev[]
 *
 * Return: 1 on success, 0 on error.
 *
 * Note that @info is reused among all error devices. Clear fields properly.
 */
int aer_get_device_error_info(struct aer_err_info *info, int i)
{
	struct pci_dev *dev;
	int type, aer;
	u16 devsta;

	if (i >= AER_MAX_MULTI_ERR_DEVICES)
		return 0;

	dev = info->dev[i];
	aer = dev->aer_cap;
	type = pci_pcie_type(dev);

	/* Must reset in this function */
	info->status = 0;
	info->mask = 0;
	info->anfe_status = 0;
	info->first_error = 0;
	info->tlp_header_valid = 0;
	info->is_cxl = pcie_is_cxl(dev);

	/* The device might not support AER */
	if (!aer) {
		if (info->severity == AER_NONFATAL) {
			pcie_capability_read_word(dev, PCI_EXP_DEVSTA, &devsta);
			if (devsta & PCI_EXP_DEVSTA_URD &&
			    !PCI_POSSIBLE_ERROR(devsta))
				info->status = PCI_ERR_UNC_UNSUP;
		}
		return 1;
	}

	if (info->severity == AER_CORRECTABLE) {
		pci_read_config_dword(dev, aer + PCI_ERR_COR_STATUS,
			&info->status);
		pci_read_config_dword(dev, aer + PCI_ERR_COR_MASK,
			&info->mask);
		if (!(info->status & ~info->mask))
			return 0;
		if (info->status & ~info->mask & PCI_ERR_COR_ADV_NFAT) {
			info->anfe_status = aer_get_anfe_status(dev);
			aer_get_uncor_info(dev, info, info->anfe_status);
		}
	} else if (type == PCI_EXP_TYPE_ROOT_PORT ||
		   type == PCI_EXP_TYPE_RC_EC ||
		   type == PCI_EXP_TYPE_DOWNSTREAM ||
		   info->severity == AER_NONFATAL) {
		u32 unmasked;

		/* Link is still healthy for IO reads */
		pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_STATUS,
			&info->status);
		pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_MASK,
			&info->mask);
		if (PCI_POSSIBLE_ERROR(info->status) ||
		    PCI_POSSIBLE_ERROR(info->mask))
			return 0;
		unmasked = aer_filter_uncor_severity(dev, info,
						     info->status &
						     ~info->mask);
		if (!unmasked)
			return 0;
		if (info->filter_uncor_severity)
			info->status = (info->status & info->mask) | unmasked;

		aer_get_uncor_info(dev, info, unmasked);
	}

	return 1;
}

static inline void aer_process_err_devices(struct aer_err_info *e_info)
{
	int i;

	/* Report all before handling them, to not lose records by reset etc. */
	for (i = 0; i < e_info->error_dev_num && e_info->dev[i]; i++) {
		if (aer_get_device_error_info(e_info, i))
			aer_print_error(e_info, i);
	}
	for (i = 0; i < e_info->error_dev_num && e_info->dev[i]; i++) {
		if (aer_get_device_error_info(e_info, i))
			handle_error_source(e_info->dev[i], e_info);
		pci_dev_put(e_info->dev[i]);
	}
}

/**
 * aer_isr_one_error_type - consume a Correctable or Uncorrectable Error
 *			    detected by Root Port or RCEC
 * @root: pointer to Root Port or RCEC that signaled AER interrupt
 * @info: pointer to AER error info
 */
static void aer_isr_one_error_type(struct pci_dev *root,
				   struct aer_err_info *info)
{
	bool found;

	if (info->id_valid)
		info->id_valid = source_id_valid(root, info->id);

	found = find_source_device(root, info);

	/*
	 * If we're going to log error messages, we've already set
	 * "info->root_ratelimit_print" and "info->ratelimit_print[i]" to
	 * non-zero (which enables printing) because this is either an
	 * ERR_FATAL or we found a device with an error logged in its AER
	 * Capability.
	 *
	 * If we didn't find the Error Source device, at least log the
	 * Requester ID from the ERR_* Message received by the Root Port or
	 * RCEC, ratelimited by the RP or RCEC.
	 */
	if (info->root_ratelimit_print ||
	    (!found && aer_ratelimit(root, info->severity)))
		aer_print_source(root, info, found);

	if (found)
		aer_process_err_devices(info);
}

/**
 * aer_isr_one_error - consume error(s) signaled by an AER interrupt from
 *		       Root Port or RCEC
 * @root: pointer to Root Port or RCEC that signaled AER interrupt
 * @e_src: pointer to an error source
 */
static void aer_isr_one_error(struct pci_dev *root,
			      struct aer_err_source *e_src)
{
	u32 status = e_src->status;

	pci_rootport_aer_stats_incr(root, e_src);

	/*
	 * There is a possibility that both correctable error and
	 * uncorrectable error being logged. Report correctable error first.
	 */
	if (status & PCI_ERR_ROOT_COR_RCV) {
		int multi = status & PCI_ERR_ROOT_MULTI_COR_RCV;
		struct aer_err_info e_info = {
			.id = ERR_COR_ID(e_src->id),
			.severity = AER_CORRECTABLE,
			.level = KERN_WARNING,
			.id_valid = 1,
			.multi_error_valid = multi ? 1 : 0,
		};

		aer_isr_one_error_type(root, &e_info);
	}

	if (status & PCI_ERR_ROOT_UNCOR_RCV) {
		int fatal = status & PCI_ERR_ROOT_FATAL_RCV;
		int multi = status & PCI_ERR_ROOT_MULTI_UNCOR_RCV;
		struct aer_err_info e_info = {
			.id = ERR_UNCOR_ID(e_src->id),
			.severity = fatal ? AER_FATAL : AER_NONFATAL,
			.level = KERN_ERR,
			.id_valid = !e_src->uncor_id_invalid,
			.multi_error_valid = multi ? 1 : 0,
			.filter_uncor_severity = e_src->filter_uncor_severity,
		};

		aer_isr_one_error_type(root, &e_info);
	}
}

/**
 * aer_isr - consume errors detected by Root Port
 * @irq: IRQ assigned to Root Port
 * @context: pointer to Root Port data structure
 *
 * Invoked, as DPC, when Root Port records new detected error
 */
static irqreturn_t aer_isr(int irq, void *context)
{
	struct pcie_device *dev = (struct pcie_device *)context;
	struct aer_rpc *rpc = get_service_data(dev);
	struct aer_err_source e_src;

	if (kfifo_is_empty(&rpc->aer_fifo))
		return IRQ_NONE;

	while (kfifo_get(&rpc->aer_fifo, &e_src))
		aer_isr_one_error(rpc->rpd, &e_src);
	return IRQ_HANDLED;
}

static irqreturn_t __aer_irq(struct aer_rpc *rpc, u32 raw_status,
			     bool have_status)
{
	struct pci_dev *rp = rpc->rpd;
	int aer = rp->aer_cap;
	struct aer_err_source e_src = {};
	u32 cmd, clear_status;

	if (rp->aer_info) {
		lockdep_assert_held(&rp->aer_info->irq_lock);
		if (!rp->aer_info->aer_irq_enabled)
			return IRQ_NONE;
		cmd = rp->aer_info->root_err_cmd & ROOT_PORT_INTR_ON_MESG_MASK;
	} else {
		if (pci_read_config_dword(rp, aer + PCI_ERR_ROOT_COMMAND,
					  &cmd) ||
		    PCI_POSSIBLE_ERROR(cmd))
			return IRQ_NONE;
		cmd &= ROOT_PORT_INTR_ON_MESG_MASK;
	}

	if (!cmd)
		return IRQ_NONE;

	if (!have_status) {
		if (pci_read_config_dword(rp, aer + PCI_ERR_ROOT_STATUS,
					  &raw_status) ||
		    PCI_POSSIBLE_ERROR(raw_status))
			return IRQ_NONE;
	}

	e_src.status = aer_filter_root_status(cmd, raw_status, &clear_status,
					      &e_src.uncor_id_invalid,
					      &e_src.filter_uncor_severity);
	if (!e_src.status)
		return IRQ_NONE;

	pci_read_config_dword(rp, aer + PCI_ERR_ROOT_ERR_SRC, &e_src.id);
	pci_write_config_dword(rp, aer + PCI_ERR_ROOT_STATUS, clear_status);

	if (!kfifo_put(&rpc->aer_fifo, e_src))
		return IRQ_HANDLED;

	return IRQ_WAKE_THREAD;
}

/**
 * aer_irq - Root Port's ISR
 * @irq: IRQ assigned to Root Port
 * @context: pointer to Root Port data structure
 *
 * Invoked when Root Port detects AER messages.
 */
static irqreturn_t aer_irq(int irq, void *context)
{
	struct pcie_device *pdev = (struct pcie_device *)context;
	struct aer_rpc *rpc = get_service_data(pdev);
	struct pci_dev *rp = rpc->rpd;
	struct aer_info *info = rp->aer_info;
	u32 status, fast_cmd;
	unsigned long flags;
	irqreturn_t ret;

	if (!info) {
		if (pci_read_config_dword(rp, rp->aer_cap + PCI_ERR_ROOT_STATUS,
					  &status) ||
		    PCI_POSSIBLE_ERROR(status) ||
		    !(status & AER_ROOT_ERR_STATUS_MASK))
			return IRQ_NONE;

		return __aer_irq(rpc, status, true);
	}

	/*
	 * Fast-path shared INTx interrupts without taking irq_lock or dirtying
	 * rp->aer_info: fast_cmd is kept as a superset of HW-enabled classes
	 * across enable/restore/update transitions, and __aer_irq() re-reads
	 * PCI_ERR_ROOT_STATUS under irq_lock before acknowledging status bits.
	 */
	fast_cmd = READ_ONCE(info->fast_cmd);
	if (!fast_cmd)
		return IRQ_NONE;

	if (pci_read_config_dword(rp, rp->aer_cap + PCI_ERR_ROOT_STATUS,
				  &status) ||
	    PCI_POSSIBLE_ERROR(status) ||
	    !aer_root_status_matches_cmd(fast_cmd, status))
		return IRQ_NONE;

	spin_lock_irqsave(&info->irq_lock, flags);
	ret = __aer_irq(rpc, 0, false);
	spin_unlock_irqrestore(&info->irq_lock, flags);

	return ret;
}

static void __aer_enable_irq(struct pci_dev *pdev)
{
	int aer = pdev->aer_cap;
	u32 reg32, readback, prev_fast = 0, mask = ROOT_PORT_INTR_ON_MESG_MASK;

	if (pdev->aer_info) {
		lockdep_assert_held(&pdev->aer_info->lock);
		lockdep_assert_held(&pdev->aer_info->irq_lock);
		if (!pdev->aer_info->aer_irq_bound)
			return;
		mask = pdev->aer_info->root_err_cmd &
		       ROOT_PORT_INTR_ON_MESG_MASK;
		prev_fast = pdev->aer_info->fast_cmd;
	}

	/* Enable Root Port's interrupt in response to error messages */
	if (pci_read_config_dword(pdev, aer + PCI_ERR_ROOT_COMMAND, &reg32) ||
	    PCI_POSSIBLE_ERROR(reg32))
		return;

	if (pdev->aer_info) {
		WRITE_ONCE(pdev->aer_info->fast_cmd, prev_fast | mask);
		/* Publish fast_cmd before enabling HW interrupts. */
		wmb();
	}

	reg32 = (reg32 & ~ROOT_PORT_INTR_ON_MESG_MASK) | mask;
	if (pci_write_config_dword(pdev, aer + PCI_ERR_ROOT_COMMAND, reg32) ||
	    pci_read_config_dword(pdev, aer + PCI_ERR_ROOT_COMMAND,
				  &readback) ||
	    PCI_POSSIBLE_ERROR(readback)) {
		if (pdev->aer_info) {
			/* Order ECAM access before restoring fast_cmd. */
			mb();
			WRITE_ONCE(pdev->aer_info->fast_cmd, prev_fast);
		}
		return;
	}

	if (pdev->aer_info) {
		pci_aer_update_saved_reg_locked(pdev, AER_SAVE_ROOT_COMMAND,
						readback);
		pdev->aer_info->aer_irq_enabled = true;
		/* Order ECAM readback before narrowing fast_cmd. */
		mb();
		WRITE_ONCE(pdev->aer_info->fast_cmd, mask);
	}
}

static void __aer_disable_irq(struct pci_dev *pdev)
{
	int aer = pdev->aer_cap;
	u32 reg32, readback;

	if (pdev->aer_info) {
		lockdep_assert_held(&pdev->aer_info->lock);
		lockdep_assert_held(&pdev->aer_info->irq_lock);
		pdev->aer_info->aer_irq_enabled = false;
	}

	if (pci_dev_is_disconnected(pdev))
		goto out;

	/* Disable Root Port's interrupt in response to error messages */
	if (pci_read_config_dword(pdev, aer + PCI_ERR_ROOT_COMMAND, &reg32) ||
	    PCI_POSSIBLE_ERROR(reg32))
		goto out;

	reg32 &= ~ROOT_PORT_INTR_ON_MESG_MASK;
	if (!pci_write_config_dword(pdev, aer + PCI_ERR_ROOT_COMMAND, reg32) &&
	    !pci_read_config_dword(pdev, aer + PCI_ERR_ROOT_COMMAND,
				   &readback) &&
	    !PCI_POSSIBLE_ERROR(readback) && pdev->aer_info)
		pci_aer_update_saved_reg_locked(pdev, AER_SAVE_ROOT_COMMAND,
						readback);

out:
	if (pdev->aer_info) {
		/* Order ECAM readback before clearing fast_cmd. */
		mb();
		WRITE_ONCE(pdev->aer_info->fast_cmd, 0);
	}
}

static void aer_disable_irq(struct pci_dev *pdev)
{
	unsigned long flags;

	pci_cfg_access_lock(pdev);
	if (pdev->aer_info) {
		spin_lock_irqsave(&pdev->aer_info->lock, flags);
		spin_lock(&pdev->aer_info->irq_lock);
		__aer_disable_irq(pdev);
		spin_unlock(&pdev->aer_info->irq_lock);
		spin_unlock_irqrestore(&pdev->aer_info->lock, flags);
	} else {
		__aer_disable_irq(pdev);
	}
	pci_cfg_access_unlock(pdev);
}

static void __aer_clear_enabled_root_status(struct pci_dev *root)
{
	u32 cmd = ROOT_PORT_INTR_ON_MESG_MASK;

	if (root->aer_info) {
		lockdep_assert_held(&root->aer_info->lock);
		lockdep_assert_held(&root->aer_info->irq_lock);
		if (!root->aer_info->aer_irq_bound)
			return;
		cmd = root->aer_info->root_err_cmd;
	}

	aer_clear_root_status_for_cmd(root, cmd);
}

static void aer_clear_and_enable_irq(struct pci_dev *root)
{
	unsigned long flags;

	pci_cfg_access_lock(root);
	if (pci_dev_is_disconnected(root))
		goto unlock;

	if (root->aer_info) {
		spin_lock_irqsave(&root->aer_info->lock, flags);
		spin_lock(&root->aer_info->irq_lock);
		__aer_clear_enabled_root_status(root);
		__aer_enable_irq(root);
		spin_unlock(&root->aer_info->irq_lock);
		spin_unlock_irqrestore(&root->aer_info->lock, flags);
	} else {
		__aer_clear_enabled_root_status(root);
		__aer_enable_irq(root);
	}

unlock:
	pci_cfg_access_unlock(root);
}

static void aer_disable_and_clear_irq(struct pci_dev *pdev)
{
	struct aer_info *info = pdev->aer_info;
	u32 cmd = ROOT_PORT_INTR_ON_MESG_MASK;
	unsigned long flags;

	pci_cfg_access_lock(pdev);
	if (info) {
		spin_lock_irqsave(&info->lock, flags);
		spin_lock(&info->irq_lock);
		__aer_disable_irq(pdev);
		if (!pci_dev_is_disconnected(pdev))
			aer_clear_root_status_for_cmd(pdev, info->root_err_cmd);
		spin_unlock(&info->irq_lock);
		spin_unlock_irqrestore(&info->lock, flags);
	} else {
		__aer_disable_irq(pdev);
		if (!pci_dev_is_disconnected(pdev))
			aer_clear_root_status_for_cmd(pdev, cmd);
	}
	pci_cfg_access_unlock(pdev);
}

#if IS_ENABLED(CONFIG_PCIE_AER_SYSFS_KUNIT_TEST)
void pci_aer_test_set_irq_bound(struct pci_dev *pdev, bool bound)
{
	unsigned long flags;

	if (!pdev->aer_info)
		return;

	pci_cfg_access_lock(pdev);
	spin_lock_irqsave(&pdev->aer_info->irq_lock, flags);
	pdev->aer_info->aer_irq_bound = bound;
	spin_unlock_irqrestore(&pdev->aer_info->irq_lock, flags);
	pci_cfg_access_unlock(pdev);
}

void pci_aer_test_enable_irq(struct pci_dev *pdev)
{
	unsigned long flags;

	pci_cfg_access_lock(pdev);
	if (pci_dev_is_disconnected(pdev))
		goto unlock;

	if (pdev->aer_info) {
		spin_lock_irqsave(&pdev->aer_info->lock, flags);
		spin_lock(&pdev->aer_info->irq_lock);
		__aer_enable_irq(pdev);
		spin_unlock(&pdev->aer_info->irq_lock);
		spin_unlock_irqrestore(&pdev->aer_info->lock, flags);
	} else {
		__aer_enable_irq(pdev);
	}

unlock:
	pci_cfg_access_unlock(pdev);
}

void pci_aer_test_disable_irq(struct pci_dev *pdev)
{
	aer_disable_irq(pdev);
}

void pci_aer_test_disable_and_clear_irq(struct pci_dev *pdev)
{
	aer_disable_and_clear_irq(pdev);
}

irqreturn_t pci_aer_test_irq(struct pci_dev *pdev, u32 *queued_status,
			     u32 *queued_id, bool *uncor_id_invalid,
			     bool *filter_uncor_severity)
{
	struct pcie_device *pcie_dev;
	struct aer_rpc *rpc;
	struct aer_err_source e_src = {};
	irqreturn_t ret;

	*queued_status = 0;
	*queued_id = 0;
	if (uncor_id_invalid)
		*uncor_id_invalid = false;
	if (filter_uncor_severity)
		*filter_uncor_severity = false;

	pcie_dev = kzalloc_obj(*pcie_dev);
	if (!pcie_dev)
		return IRQ_NONE;

	rpc = kzalloc_obj(*rpc);
	if (!rpc) {
		kfree(pcie_dev);
		return IRQ_NONE;
	}

	rpc->rpd = pdev;
	INIT_KFIFO(rpc->aer_fifo);
	set_service_data(pcie_dev, rpc);

	ret = aer_irq(0, pcie_dev);
	if (kfifo_get(&rpc->aer_fifo, &e_src)) {
		*queued_status = e_src.status;
		*queued_id = e_src.id;
		if (uncor_id_invalid)
			*uncor_id_invalid = e_src.uncor_id_invalid;
		if (filter_uncor_severity)
			*filter_uncor_severity = e_src.filter_uncor_severity;
	}

	kfree(rpc);
	kfree(pcie_dev);
	return ret;
}

bool pci_aer_test_match_device(struct pci_dev *dev, u16 err_src_id,
			       int severity, bool id_valid,
			       bool multi_error, bool filter_severity,
			       u32 *out_status)
{
	struct aer_err_info e_info = {
		.id = err_src_id,
		.severity = severity,
		.id_valid = id_valid,
		.multi_error_valid = multi_error,
		.filter_uncor_severity = filter_severity,
	};

	if (out_status)
		*out_status = 0;

	if (!is_error_source(dev, &e_info))
		return false;

	e_info.dev[0] = dev;
	e_info.error_dev_num = 1;
	if (!aer_get_device_error_info(&e_info, 0))
		return false;

	if (out_status)
		*out_status = e_info.status;
	return true;
}

void pci_aer_test_clear_and_enable_irq(struct pci_dev *pdev)
{
	aer_clear_and_enable_irq(pdev);
}
#endif
static int clear_status_iter(struct pci_dev *dev, void *data)
{
	u16 devctl;

	/* Skip if pci_enable_pcie_error_reporting() hasn't been called yet */
	pcie_capability_read_word(dev, PCI_EXP_DEVCTL, &devctl);
	if (!(devctl & PCI_EXP_AER_FLAGS))
		return 0;

	pci_aer_clear_status(dev);
	pcie_clear_device_status(dev);
	return 0;
}

/**
 * aer_enable_rootport - enable Root Port's interrupts when receiving messages
 * @rpc: pointer to a Root Port data structure
 *
 * Invoked when PCIe bus loads AER service driver.
 */
static void aer_enable_rootport(struct aer_rpc *rpc)
{
	struct pci_dev *pdev = rpc->rpd;
	int aer = pdev->aer_cap;
	u16 reg16;
	u32 reg32;

	/* Clear PCIe Capability's Device Status */
	if (!pcie_capability_read_word(pdev, PCI_EXP_DEVSTA, &reg16) &&
	    !PCI_POSSIBLE_ERROR(reg16) && reg16)
		pcie_capability_write_word(pdev, PCI_EXP_DEVSTA, reg16);

	/* Disable system error generation in response to error messages */
	pcie_capability_clear_word(pdev, PCI_EXP_RTCTL,
				   SYSTEM_ERROR_INTR_ON_MESG_MASK);

	/*
	 * Clear error status of agents reporting to this Root Port or RCEC
	 * if an enabled error class has a pending Root Error Status latch.
	 */
	if (!pci_read_config_dword(pdev, aer + PCI_ERR_ROOT_STATUS, &reg32) &&
	    !PCI_POSSIBLE_ERROR(reg32) &&
	    aer_root_status_matches_cmd(pci_aer_root_err_cmd(pdev), reg32)) {
		if (pci_pcie_type(pdev) == PCI_EXP_TYPE_RC_EC)
			pcie_walk_rcec(pdev, clear_status_iter, NULL);
		else if (pdev->subordinate)
			pci_walk_bus(pdev->subordinate, clear_status_iter,
				     NULL);
	}

	if (!pci_read_config_dword(pdev, aer + PCI_ERR_COR_STATUS, &reg32) &&
	    !PCI_POSSIBLE_ERROR(reg32) && reg32)
		pci_write_config_dword(pdev, aer + PCI_ERR_COR_STATUS, reg32);
	if (!pci_read_config_dword(pdev, aer + PCI_ERR_UNCOR_STATUS, &reg32) &&
	    !PCI_POSSIBLE_ERROR(reg32) && reg32)
		pci_write_config_dword(pdev, aer + PCI_ERR_UNCOR_STATUS, reg32);

	aer_clear_and_enable_irq(pdev);
}

/**
 * aer_disable_rootport - disable Root Port's interrupts when receiving messages
 * @rpc: pointer to a Root Port data structure
 *
 * Invoked when PCIe bus unloads AER service driver.
 */
static void aer_disable_rootport(struct aer_rpc *rpc)
{
	aer_disable_and_clear_irq(rpc->rpd);
}

/**
 * aer_remove - clean up resources
 * @dev: pointer to the pcie_dev data structure
 *
 * Invoked when PCI Express bus unloads or AER probe fails.
 */
static void aer_remove(struct pcie_device *dev)
{
	struct aer_rpc *rpc = get_service_data(dev);
	struct pci_dev *port = rpc->rpd;
	unsigned long flags;

	if (port->aer_info) {
		pci_cfg_access_lock(port);
		spin_lock_irqsave(&port->aer_info->irq_lock, flags);
		port->aer_info->aer_irq_bound = false;
		spin_unlock_irqrestore(&port->aer_info->irq_lock, flags);
		pci_cfg_access_unlock(port);
	}
	aer_disable_rootport(rpc);
}

/**
 * aer_probe - initialize resources
 * @dev: pointer to the pcie_dev data structure
 *
 * Invoked when PCI Express bus loads AER service driver.
 */
static int aer_probe(struct pcie_device *dev)
{
	int status;
	unsigned long flags;
	struct aer_rpc *rpc;
	struct device *device = &dev->device;
	struct pci_dev *port = dev->port;

	BUILD_BUG_ON(ARRAY_SIZE(aer_correctable_error_string) <
		     AER_MAX_TYPEOF_COR_ERRS);
	BUILD_BUG_ON(ARRAY_SIZE(aer_uncorrectable_error_string) <
		     AER_MAX_TYPEOF_UNCOR_ERRS);

	/* Limit to Root Ports or Root Complex Event Collectors */
	if ((pci_pcie_type(port) != PCI_EXP_TYPE_RC_EC) &&
	    (pci_pcie_type(port) != PCI_EXP_TYPE_ROOT_PORT))
		return -ENODEV;

	rpc = devm_kzalloc(device, sizeof(struct aer_rpc), GFP_KERNEL);
	if (!rpc)
		return -ENOMEM;

	rpc->rpd = port;
	INIT_KFIFO(rpc->aer_fifo);
	set_service_data(dev, rpc);

	/*
	 * Disable any firmware- or kexec-enabled AER Root Port interrupts
	 * before requesting the IRQ: aer_irq() returns IRQ_NONE while
	 * aer_irq_enabled is false, so an enabled pending level-triggered
	 * INTx would otherwise storm until aer_enable_rootport() runs.
	 */
	aer_disable_irq(port);

	status = devm_request_threaded_irq(device, dev->irq, aer_irq, aer_isr,
					   IRQF_SHARED, "aerdrv", dev);
	if (status) {
		pci_err(port, "request AER IRQ %d failed\n", dev->irq);
		return status;
	}

	if (port->aer_info) {
		pci_cfg_access_lock(port);
		spin_lock_irqsave(&port->aer_info->irq_lock, flags);
		port->aer_info->aer_irq_bound = true;
		spin_unlock_irqrestore(&port->aer_info->irq_lock, flags);
		pci_cfg_access_unlock(port);
	}

	cxl_rch_enable_rcec(port);
	aer_enable_rootport(rpc);
	pci_info(port, "enabled with IRQ %d\n", dev->irq);
	return 0;
}

static int aer_suspend(struct pcie_device *dev)
{
	struct aer_rpc *rpc = get_service_data(dev);

	aer_disable_rootport(rpc);
	return 0;
}

static int aer_resume(struct pcie_device *dev)
{
	struct aer_rpc *rpc = get_service_data(dev);

	aer_enable_rootport(rpc);
	return 0;
}

/**
 * aer_root_reset - reset Root Port hierarchy, RCEC, or RCiEP
 * @dev: pointer to Root Port, RCEC, or RCiEP
 *
 * Invoked by Port Bus driver when performing reset.
 */
static pci_ers_result_t aer_root_reset(struct pci_dev *dev)
{
	int type = pci_pcie_type(dev);
	struct pci_dev *root;
	int aer;
	struct pci_host_bridge *host = pci_find_host_bridge(dev->bus);
	int rc;

	/*
	 * Only Root Ports and RCECs have AER Root Command and Root Status
	 * registers.  If "dev" is an RCiEP, the relevant registers are in
	 * the RCEC.
	 */
	if (type == PCI_EXP_TYPE_RC_END)
		root = dev->rcec;
	else
		root = pcie_find_root_port(dev);

	/*
	 * If the platform retained control of AER, an RCiEP may not have
	 * an RCEC visible to us, so dev->rcec ("root") may be NULL.  In
	 * that case, firmware is responsible for these registers.
	 */
	aer = root ? root->aer_cap : 0;

	if (host->native_aer && aer)
		aer_disable_irq(root);

	if (type == PCI_EXP_TYPE_RC_EC || type == PCI_EXP_TYPE_RC_END) {
		rc = pcie_reset_flr(dev, PCI_RESET_DO_RESET);
		if (!rc)
			pci_info(dev, "has been reset\n");
		else
			pci_info(dev, "not reset (no FLR support: %d)\n", rc);
	} else {
		rc = pci_bus_error_reset(dev);
		pci_info(dev, "%s Port link has been reset (%d)\n",
			pci_is_root_bus(dev->bus) ? "Root" : "Downstream", rc);
	}

	if (host->native_aer && aer)
		aer_clear_and_enable_irq(root);

	return rc ? PCI_ERS_RESULT_DISCONNECT : PCI_ERS_RESULT_RECOVERED;
}

static struct pcie_port_service_driver aerdriver = {
	.name		= "aer",
	.port_type	= PCIE_ANY_PORT,
	.service	= PCIE_PORT_SERVICE_AER,

	.probe		= aer_probe,
	.suspend	= aer_suspend,
	.resume		= aer_resume,
	.remove		= aer_remove,
};

/**
 * pcie_aer_init - register AER service driver
 *
 * Invoked when AER service driver is loaded.
 */
int __init pcie_aer_init(void)
{
	if (!pci_aer_available())
		return -ENXIO;
	return pcie_port_service_register(&aerdriver);
}
