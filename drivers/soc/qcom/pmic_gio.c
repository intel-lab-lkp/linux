// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/auxiliary_bus.h>
#include <linux/bsearch.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/soc/qcom/pmic_gio.h>
#include <linux/soc/qcom/pmic_gio_regs.h>
#include <linux/unaligned.h>

#define PMIC_GIO_REG_ADDR_BYTES		4
#define PMIC_GIO_MAX_XFER_SIZE		1024

struct pmic_gio_irq {
	u8 peripheral_id;
	u8 alert_id;
};

struct pmic_gio_irq_chip {
	const struct pmic_gio_irq *irqs;
	int num_irqs;
};

struct pmic_gio_reg_block {
	u32 base;
	u16 size;
	bool writeable;
};

struct pmic_gio_alert_data {
	struct mutex dispatch_lock; /* Serialize alert publication and dispatch */
	struct mutex data_lock; /* Protect alert data payload */
	u8 payload[PMIC_GIO_ALERT_PAYLOAD_SIZE];
};

struct pmic_gio_irq_chip_data {
	const struct pmic_gio_irq_chip *chip;
	struct fwnode_handle *fwnode;
	struct irq_domain *domain;
	unsigned int *virqs;
	struct pmic_gio_alert_data *alerts;
};

struct pmic_gio_notifier {
	struct pmic_gio_device *gio;
	struct notifier_block *nb;
};

/*
 * Every register block defined for the GIO peripherals. The firmware
 * requires all registers of a block to be fetched/stored in a single
 * block-aligned transaction.
 *
 * pmic_gio_reg_blocks[] must be kept sorted by base address
 */
static const struct pmic_gio_reg_block pmic_gio_reg_blocks[] = {
	/* CORE */
	{ GIO_CORE_IF_VERSION_ADDR, GIO_CORE_IF_VERSION_SIZE, false },
	{ GIO_CORE_ALERT_STATUS_ADDR, GIO_CORE_ALERT_STATUS_SIZE, false },
	{ GIO_CORE_LAST_ALERT_ADDR, GIO_CORE_LAST_ALERT_SIZE, false },
	{ GIO_CORE_GLOBAL_ALERT_CTRL_ADDR, GIO_CORE_GLOBAL_ALERT_CTRL_SIZE, true },
	{ GIO_CORE_HOST_STATE_ADDR, GIO_CORE_HOST_STATE_SIZE, true },
	{ GIO_CORE_SYSTEM_STATE_ADDR, GIO_CORE_SYSTEM_STATE_SIZE, true },
	{ GIO_CORE_LAST_ERROR_ADDR, GIO_CORE_LAST_ERROR_SIZE, true },

	/* BATT */
	{ GIO_BATT_IF_VERSION_ADDR, GIO_BATT_IF_VERSION_SIZE, false },
	{ GIO_BATT_ALERT_STATUS_ADDR, GIO_BATT_ALERT_STATUS_SIZE, false },
	{ GIO_BATT_LAST_ALERT_ADDR, GIO_BATT_LAST_ALERT_SIZE, false },
	{ GIO_BATT_BPRT_ADDR, GIO_BATT_BPRT_SIZE, false },
	{ GIO_BATT_BCTI_ADDR, GIO_BATT_BCTI_SIZE, true },
	{ GIO_BATT_BCT_ADDR, GIO_BATT_BCT_SIZE, false },
	{ GIO_BATT_BIX_ADDR, GIO_BATT_BIX_SIZE, false },
	{ GIO_BATT_BPC_ADDR, GIO_BATT_BPC_SIZE, false },
	{ GIO_BATT_BPS_ADDR, GIO_BATT_BPS_SIZE, false },
	{ GIO_BATT_BPT_ADDR, GIO_BATT_BPT_SIZE, true },
	{ GIO_BATT_BPTS_ADDR, GIO_BATT_BPTS_SIZE, false },
	{ GIO_BATT_BST_ADDR, GIO_BATT_BST_SIZE, false },
	{ GIO_BATT_BATTERY_PRESENT_OCV_ADDR, GIO_BATT_BATTERY_PRESENT_OCV_SIZE, false },
	{ GIO_BATT_BTH_ADDR, GIO_BATT_BTH_SIZE, true },
	{ GIO_BATT_BTMI_ADDR, GIO_BATT_BTMI_SIZE, true },
	{ GIO_BATT_BTM_ADDR, GIO_BATT_BTM_SIZE, false },
	{ GIO_BATT_BTP_ADDR, GIO_BATT_BTP_SIZE, true },
	{ GIO_BATT_PSR_ADDR, GIO_BATT_PSR_SIZE, false },
	{ GIO_BATT_PIF_ADDR, GIO_BATT_PIF_SIZE, false },
	{ GIO_BATT_SHIP_MODE_EN_ADDR, GIO_BATT_SHIP_MODE_EN_SIZE, true },
	{ GIO_BATT_PCS_ADDR, GIO_BATT_PCS_SIZE, false },
	{ GIO_BATT_MNO_ADDR, GIO_BATT_MNO_SIZE, false },
	{ GIO_BATT_SNO_ADDR, GIO_BATT_SNO_SIZE, false },
	{ GIO_BATT_OTY_ADDR, GIO_BATT_OTY_SIZE, false },
	{ GIO_BATT_OIF_ADDR, GIO_BATT_OIF_SIZE, false },
	{ GIO_BATT_PORTABLE_BATTERY_INFO_ADDR, GIO_BATT_PORTABLE_BATTERY_INFO_SIZE, false },
	{ GIO_BATT_BMD_ADDR, GIO_BATT_BMD_SIZE, false },
	{ GIO_BATT_BMC_ADDR, GIO_BATT_BMC_SIZE, true },
	{ GIO_BATT_MISC_CONFIG_ADDR, GIO_BATT_MISC_CONFIG_SIZE, true },

	/* USBC */
	{ GIO_USBC_IF_VERSION_ADDR, GIO_USBC_IF_VERSION_SIZE, false },
	{ GIO_USBC_ALERT_STATUS_ADDR, GIO_USBC_ALERT_STATUS_SIZE, false },
	{ GIO_USBC_LAST_ALERT_ADDR, GIO_USBC_LAST_ALERT_SIZE, false },
	{ GIO_USBC_UCSI_VERSION_REG, GIO_USBC_UCSI_VERSION_SIZE, false },
	{ GIO_USBC_UCSI_CCI_REG, GIO_USBC_UCSI_CCI_SIZE, false },
	{ GIO_USBC_UCSI_CONTROL_REG, GIO_USBC_UCSI_CONTROL_SIZE, true },
	{ GIO_USBC_UCSI_MESSAGE_IN_REG, GIO_USBC_UCSI_MESSAGE_IN_SIZE, false },
	{ GIO_USBC_UCSI_MSGINX_REG, GIO_USBC_UCSI_MSGINX_SIZE, false },
	{ GIO_USBC_UCSI_MESSAGE_OUT_REG, GIO_USBC_UCSI_MESSAGE_OUT_SIZE, true },
	{ GIO_USBC_UCSI_MSGOUTX_ADDR, GIO_USBC_UCSI_MSGOUTX_SIZE, true },
	{ GIO_USBC_UCSI_PAN_ADDR, GIO_USBC_UCSI_PAN_SIZE, false },
	{ GIO_USBC_PAN_CMD_ADDR, GIO_USBC_PAN_CMD_SIZE, true },
	{ GIO_USBC_RTMR_INFO_ADDR, GIO_USBC_RTMR_INFO_SIZE, false },
	{ GIO_USBC_RTMR_FW_UPDATE_ADDR, GIO_USBC_RTMR_FW_UPDATE_SIZE, true },
	{ GIO_USBC_USBCFG_ADDR, GIO_USBC_USBCFG_SIZE, true },
	{ GIO_USBC_DAM_CTRL_ADDR, GIO_USBC_DAM_CTRL_SIZE, true },
	{ GIO_USBC_DAM_CTRL_CFG_ADDR, GIO_USBC_DAM_CTRL_CFG_SIZE, false },

	/* SVC */
	{ GIO_SVC_IF_VERSION_ADDR, GIO_SVC_IF_VERSION_SIZE, false },
	{ GIO_SVC_ALERT_STATUS_ADDR, GIO_SVC_ALERT_STATUS_SIZE, false },
	{ GIO_SVC_LAST_ALERT_ADDR, GIO_SVC_LAST_ALERT_SIZE, false },
	{ GIO_SVC_UEFI_ACTION_ADDR, GIO_SVC_UEFI_ACTION_SIZE, false },
	{ GIO_SVC_POWER_OK_ADDR, GIO_SVC_POWER_OK_SIZE, false },
	{ GIO_SVC_OOB_REQUEST_ACTION_ADDR, GIO_SVC_OOB_REQUEST_ACTION_SIZE, true },
	{ GIO_SVC_OOB_RTCTMR_VOTE_ADDR, GIO_SVC_OOB_RTCTMR_VOTE_SIZE, true },
	{ GIO_SVC_CLT0_REQUEST_ACTION_ADDR, GIO_SVC_CLT0_REQUEST_ACTION_SIZE, true },
	{ GIO_SVC_CLT0_RTCTMR_VOTE_ADDR, GIO_SVC_CLT0_RTCTMR_VOTE_SIZE, true },
	{ GIO_SVC_SYS_SET_POWER_STATE_ADDR, GIO_SVC_SYS_SET_POWER_STATE_SIZE, true },
	{ GIO_SVC_TAD_RT_ADDR, GIO_SVC_TAD_RT_SIZE, true },
	{ GIO_SVC_TAD_GWS_ADDR, GIO_SVC_TAD_GWS_SIZE, false },
	{ GIO_SVC_TAD_CWS_ADDR, GIO_SVC_TAD_CWS_SIZE, true },
	{ GIO_SVC_TAD_TPA_ADDR, GIO_SVC_TAD_TPA_SIZE, true },
	{ GIO_SVC_TAD_TPD_ADDR, GIO_SVC_TAD_TPD_SIZE, true },
	{ GIO_SVC_TAD_TVA_ADDR, GIO_SVC_TAD_TVA_SIZE, true },
	{ GIO_SVC_TAD_TVD_ADDR, GIO_SVC_TAD_TVD_SIZE, true },
	{ GIO_SVC_LID_SETTING_ADDR, GIO_SVC_LID_SETTING_SIZE, true },

	/* SETTING */
	{ GIO_SETTING_IF_VERSION_ADDR, GIO_SETTING_IF_VERSION_SIZE, false },
	{ GIO_SETTING_ALERT_STATUS_ADDR, GIO_SETTING_ALERT_STATUS_SIZE, false },
	{ GIO_SETTING_LAST_ALERT_ADDR, GIO_SETTING_LAST_ALERT_SIZE, false },
	{ GIO_SETTING_SYS_PWR_CFG_ADDR, GIO_SETTING_SYS_PWR_CFG_SIZE, true },
	{ GIO_SETTING_BATT_AUTH_ADDR, GIO_SETTING_BATT_AUTH_SIZE, true },
	{ GIO_SETTING_CHG_LIMIT_ADDR, GIO_SETTING_CHG_LIMIT_SIZE, true },
	{ GIO_SETTING_BOOT_ADDR, GIO_SETTING_BOOT_SIZE, true },
	{ GIO_SETTING_USBC_ADDR, GIO_SETTING_USBC_SIZE, true },
	{ GIO_SETTING_HOST_MAC_ADDR_ADDR, GIO_SETTING_HOST_MAC_ADDR_SIZE, true },
	{ GIO_SETTING_AOU_ADDR, GIO_SETTING_AOU_SIZE, true },
	{ GIO_SETTING_PSM_ADDR, GIO_SETTING_PSM_SIZE, true },
	{ GIO_SETTING_USB_WAKE_ON_LAN_ADDR, GIO_SETTING_USB_WAKE_ON_LAN_SIZE, true },
	{ GIO_SETTING_EPM_USBC_ADDR, GIO_SETTING_EPM_USBC_SIZE, true },
	{ GIO_SETTING_OFFMODE_SHIPMODE_ADDR, GIO_SETTING_OFFMODE_SHIPMODE_SIZE, true },
	{ GIO_SETTING_RTC_TIMER_FOR_EOC_ADDR, GIO_SETTING_RTC_TIMER_FOR_EOC_SIZE, true },
	{ GIO_SETTING_INTL_CHG_ADDR, GIO_SETTING_INTL_CHG_SIZE, true },
	{ GIO_SETTING_CMD_ADDR, GIO_SETTING_CMD_SIZE, true },

	/* DBG */
	{ GIO_DBG_IF_VERSION_ADDR, GIO_DBG_IF_VERSION_SIZE, false },
	{ GIO_DBG_ALERT_STATUS_ADDR, GIO_DBG_ALERT_STATUS_SIZE, false },
	{ GIO_DBG_LAST_ALERT_ADDR, GIO_DBG_LAST_ALERT_SIZE, false },
	{ GIO_DBG_BCLIBAT_ADDR, GIO_DBG_BCLIBAT_SIZE, true },
	{ GIO_DBG_BCLVBAT_ADDR, GIO_DBG_BCLVBAT_SIZE, true },
	{ GIO_DBG_BCLIBAT_DGL_TIMER_ADDR, GIO_DBG_BCLIBAT_DGL_TIMER_SIZE, true },
	{ GIO_DBG_BCLVBAT_DGL_TIMER_ADDR, GIO_DBG_BCLVBAT_DGL_TIMER_SIZE, true },
	{ GIO_DBG_BCL_CLR_TIMER_ADDR, GIO_DBG_BCL_CLR_TIMER_SIZE, true },
	{ GIO_DBG_CHG_DIE_TEMP_TH_ADDR, GIO_DBG_CHG_DIE_TEMP_TH_SIZE, true },
	{ GIO_DBG_CHG_CONN_TEMP_TH_ADDR, GIO_DBG_CHG_CONN_TEMP_TH_SIZE, true },
	{ GIO_DBG_SPMI_WRITE_ADDR, GIO_DBG_SPMI_WRITE_SIZE, true },
	{ GIO_DBG_LOG_LEVEL_ADDR, GIO_DBG_LOG_LEVEL_SIZE, true },
	{ GIO_DBG_LOG_CAT_ADDR, GIO_DBG_LOG_CAT_SIZE, true },

	/* OEM */
	{ GIO_OEM_IF_VERSION_ADDR, GIO_OEM_IF_VERSION_SIZE, false },
	{ GIO_OEM_ALERT_STATUS_ADDR, GIO_OEM_ALERT_STATUS_SIZE, false },
	{ GIO_OEM_LAST_ALERT_ADDR, GIO_OEM_LAST_ALERT_SIZE, false },
	{ GIO_OEM_OP_RW_ADDR, GIO_OEM_OP_RW_SIZE, true },
	{ GIO_OEM_I2C_PROXY_CONFIG_ADDR, GIO_OEM_I2C_PROXY_CONFIG_SIZE, true },
	{ GIO_OEM_I2C_PROXY_DATA_ADDR, GIO_OEM_I2C_PROXY_DATA_SIZE, true },
};

static int pmic_gio_reg_block_cmp(const void *key, const void *elt)
{
	const unsigned int *reg = key;
	const struct pmic_gio_reg_block *block = elt;

	if (*reg < block->base)
		return -1;
	if (*reg > block->base)
		return 1;

	return 0;
}

static const struct pmic_gio_reg_block *pmic_gio_find_reg_block(unsigned int reg)
{
	return bsearch(&reg, pmic_gio_reg_blocks, ARRAY_SIZE(pmic_gio_reg_blocks),
		       sizeof(pmic_gio_reg_blocks[0]), pmic_gio_reg_block_cmp);
}

static const struct pmic_gio_reg_block *pmic_gio_validate_access(unsigned int reg,
								 size_t len)
{
	const struct pmic_gio_reg_block *block = pmic_gio_find_reg_block(reg);

	if (!block || !len)
		return NULL;

	if (len != block->size)
		return NULL;

	return block;
}

static bool pmic_gio_readable_reg(struct device *dev, unsigned int reg)
{
	return !!pmic_gio_find_reg_block(reg);
}

static bool pmic_gio_writeable_reg(struct device *dev, unsigned int reg)
{
	const struct pmic_gio_reg_block *block = pmic_gio_find_reg_block(reg);

	return block && block->writeable;
}

/*
 * For registers in a block whose size exceeds 4 bytes, mark them as
 * precious registers to prevent regmap debugfs from accessing a torn
 * register one at a time.
 */
static bool pmic_gio_precious_reg(struct device *dev, unsigned int reg)
{
	const struct pmic_gio_reg_block *block = pmic_gio_find_reg_block(reg);

	return block && block->size > PMIC_GIO_REG_GRANULARITY;
}

static const struct regmap_config pmic_gio_default_regmap_config = {
	.reg_bits	= 32,
	.val_bits	= PMIC_GIO_REG_GRANULARITY * 8,
	.reg_stride	= PMIC_GIO_REG_GRANULARITY,
	.max_register	= GIO_MAX_REG_ADDR,
	.readable_reg	= pmic_gio_readable_reg,
	.writeable_reg	= pmic_gio_writeable_reg,
	.precious_reg	= pmic_gio_precious_reg,
	.name		= "pmic-gio",
};

static const struct pmic_gio_irq pmic_gio_default_irqs[] = {
	{ GIO_BATT_PERIPHERAL_ID, GIO_ALERT_BATT_STATUS_CHANGE },
	{ GIO_BATT_PERIPHERAL_ID, GIO_ALERT_BATT_INFO_CHANGE },
	{ GIO_BATT_PERIPHERAL_ID, GIO_ALERT_BATT_MAINTENANCE_STATUS_CHANGE },
	{ GIO_BATT_PERIPHERAL_ID, GIO_ALERT_BATT_POWER_STATE_CHANGE },
	{ GIO_BATT_PERIPHERAL_ID, GIO_ALERT_BATT_POWER_SOURCE_INFO_CHANGE },
	{ GIO_USBC_PERIPHERAL_ID, GIO_ALERT_USBC_UCSI_CCI },
	{ GIO_USBC_PERIPHERAL_ID, GIO_ALERT_USBC_PAN },
	{ GIO_SVC_PERIPHERAL_ID, GIO_ALERT_SVC_POWER_OK_CHANGED },
	{ GIO_SVC_PERIPHERAL_ID, GIO_ALERT_SVC_SHUTDOWN },
	{ GIO_SVC_PERIPHERAL_ID, GIO_ALERT_SVC_RESET },
	{ GIO_OEM_PERIPHERAL_ID, GIO_ALERT_OEM_OP_NOTIFY },
};

static const struct pmic_gio_irq_chip pmic_gio_default_irq_chip = {
	.irqs = pmic_gio_default_irqs,
	.num_irqs = ARRAY_SIZE(pmic_gio_default_irqs),
};

static int pmic_gio_regmap_bus_read(void *context, const void *reg, size_t reg_size,
				    void *val, size_t val_size)
{
	const struct pmic_gio_reg_block *block;
	struct pmic_gio_device *gio = context;
	u32 addr;

	if (!READ_ONCE(gio->online))
		return -ENOTCONN;

	if (reg_size != PMIC_GIO_REG_ADDR_BYTES)
		return -EINVAL;

	addr = get_unaligned_le32(reg);
	block = pmic_gio_validate_access(addr, val_size);
	if (!block)
		return -EINVAL;

	return gio->ops->read(gio, addr, val, val_size);
}

static int pmic_gio_regmap_bus_gather_write(void *context, const void *reg, size_t reg_size,
					    const void *val, size_t val_size)
{
	const struct pmic_gio_reg_block *block;
	struct pmic_gio_device *gio = context;
	u32 addr;

	if (!READ_ONCE(gio->online))
		return -ENOTCONN;

	if (reg_size != PMIC_GIO_REG_ADDR_BYTES)
		return -EINVAL;

	addr = get_unaligned_le32(reg);
	block = pmic_gio_validate_access(addr, val_size);
	if (!block || !block->writeable)
		return -EINVAL;

	return gio->ops->write(gio, addr, val, val_size);
}

static int pmic_gio_regmap_bus_write(void *context, const void *data, size_t count)
{
	const u8 *val;

	if (count < PMIC_GIO_REG_ADDR_BYTES)
		return -EINVAL;

	val = (const u8 *)data + PMIC_GIO_REG_ADDR_BYTES;

	return pmic_gio_regmap_bus_gather_write(context, data, PMIC_GIO_REG_ADDR_BYTES,
						val, count - PMIC_GIO_REG_ADDR_BYTES);
}

static const struct regmap_bus pmic_gio_regmap_bus = {
	.read = pmic_gio_regmap_bus_read,
	.write = pmic_gio_regmap_bus_write,
	.gather_write = pmic_gio_regmap_bus_gather_write,
	.reg_format_endian_default = REGMAP_ENDIAN_LITTLE,
	.val_format_endian_default = REGMAP_ENDIAN_LITTLE,
	.max_raw_read = PMIC_GIO_MAX_XFER_SIZE,
	.max_raw_write = PMIC_GIO_MAX_XFER_SIZE,
};

/* The alert IRQ couldn't be masked/unmasked separately */
static void pmic_gio_irq_dummy(struct irq_data *data)
{
}

static const struct irq_chip pmic_gio_irq_chip_ops = {
	.name = "pmic-gio",
	.irq_mask = pmic_gio_irq_dummy,
	.irq_unmask = pmic_gio_irq_dummy,
};

static int pmic_gio_irq_domain_map(struct irq_domain *d, unsigned int virq,
				   irq_hw_number_t hwirq)
{
	irq_set_chip_data(virq, d->host_data);
	irq_set_chip_and_handler(virq, &pmic_gio_irq_chip_ops, handle_simple_irq);
	irq_set_nested_thread(virq, true);
	irq_set_noprobe(virq);

	return 0;
}

static int pmic_gio_irq_to_hwirq(const struct pmic_gio_irq_chip *chip, u8 peripheral_id,
				 u8 alert_id, irq_hw_number_t *hwirq)
{
	int i;

	for (i = 0; i < chip->num_irqs; i++) {
		if (chip->irqs[i].peripheral_id == peripheral_id &&
		    chip->irqs[i].alert_id == alert_id) {
			*hwirq = i;
			return 0;
		}
	}

	return -ENOENT;
}

static int pmic_gio_irq_domain_xlate(struct irq_domain *d, struct device_node *node,
				     const u32 *intspec, unsigned int intsize,
				     unsigned long *out_hwirq, unsigned int *out_type)
{
	struct pmic_gio_irq_chip_data *chip_data = d->host_data;

	if (intsize != 2 || intspec[0] > 0xff || intspec[1] > 0xff)
		return -EINVAL;

	*out_type = IRQ_TYPE_NONE;

	return pmic_gio_irq_to_hwirq(chip_data->chip, intspec[0], intspec[1], out_hwirq);
}

static const struct irq_domain_ops pmic_gio_irq_domain_ops = {
	.map = pmic_gio_irq_domain_map,
	.xlate = pmic_gio_irq_domain_xlate,
};

static int pmic_gio_add_irq_chip(struct pmic_gio_device *gio,
				 struct pmic_gio_irq_chip_data **data)
{
	const struct pmic_gio_irq_chip *chip = &pmic_gio_default_irq_chip;
	int virq;

	struct pmic_gio_irq_chip_data *chip_data __free(kfree) =
				kzalloc_obj(*chip_data, GFP_KERNEL);
	if (!chip_data)
		return -ENOMEM;

	unsigned int *virqs __free(kfree) =
		kcalloc(chip->num_irqs, sizeof(*virqs), GFP_KERNEL);
	if (!virqs)
		return -ENOMEM;

	struct pmic_gio_alert_data *alerts __free(kfree) =
		kcalloc(chip->num_irqs, sizeof(*alerts), GFP_KERNEL);
	if (!alerts)
		return -ENOMEM;

	chip_data->chip = chip;

	chip_data->fwnode = dev_fwnode(gio->dev);
	if (!chip_data->fwnode)
		return -ENODEV;

	chip_data->domain = irq_domain_create_linear(chip_data->fwnode, chip->num_irqs,
						     &pmic_gio_irq_domain_ops, chip_data);
	if (!chip_data->domain)
		return -ENOMEM;

	for (int i = 0; i < chip->num_irqs; i++) {
		mutex_init(&alerts[i].dispatch_lock);
		mutex_init(&alerts[i].data_lock);

		virq = irq_create_mapping(chip_data->domain, i);
		if (!virq) {
			while (i--)
				irq_dispose_mapping(virqs[i]);
			irq_domain_remove(chip_data->domain);
			return -EINVAL;
		}
		virqs[i] = virq;
	}

	chip_data->virqs = no_free_ptr(virqs);
	chip_data->alerts = no_free_ptr(alerts);
	*data = chip_data;
	gio->chip_data = no_free_ptr(chip_data);

	return 0;
}

static void pmic_gio_irq_chip_devm_release(void *data)
{
	struct pmic_gio_irq_chip_data *chip_data = data;

	for (int i = 0; i < chip_data->chip->num_irqs; i++)
		irq_dispose_mapping(chip_data->virqs[i]);

	irq_domain_remove(chip_data->domain);
	kfree(chip_data->alerts);
	kfree(chip_data->virqs);
	kfree(chip_data);
}

/**
 * devm_pmic_gio_register - register a GIO device backed by a transport
 * @dev: transport device owning the GIO instance
 * @ops: transport callbacks; @ops->read and @ops->write are mandatory
 * @drvdata: transport private data, available to the callbacks
 *
 * Sets up the GIO regmap and alert irqchip. All resources are devm-managed
 * against @dev and released when @dev is unbound.
 *
 * @ops is retained by reference, not copied, and must stay valid for the
 * lifetime of @dev (a static const table is the expected usage).
 *
 * Return: the GIO device on success or an ERR_PTR() on failure.
 */
struct pmic_gio_device *devm_pmic_gio_register(struct device *dev,
					       const struct pmic_gio_device_ops *ops,
					       void *drvdata)
{
	struct pmic_gio_irq_chip_data *chip_data;
	struct pmic_gio_device *gio;
	int ret;

	if (!ops || !ops->read || !ops->write)
		return ERR_PTR(-EINVAL);

	gio = devm_kzalloc(dev, sizeof(*gio), GFP_KERNEL);
	if (!gio)
		return ERR_PTR(-ENOMEM);

	gio->dev = dev;
	gio->ops = ops;
	gio->drvdata = drvdata;
	spin_lock_init(&gio->state_lock);
	ATOMIC_INIT_NOTIFIER_HEAD(&gio->state_notifiers);

	gio->regmap = devm_regmap_init(gio->dev, &pmic_gio_regmap_bus, gio,
				       &pmic_gio_default_regmap_config);
	if (IS_ERR(gio->regmap))
		return ERR_CAST(gio->regmap);

	ret = pmic_gio_add_irq_chip(gio, &chip_data);
	if (ret)
		return ERR_PTR(ret);

	ret = devm_add_action_or_reset(dev, pmic_gio_irq_chip_devm_release, chip_data);
	if (ret)
		return ERR_PTR(ret);

	return gio;
}
EXPORT_SYMBOL_GPL(devm_pmic_gio_register);

/**
 * pmic_gio_set_state - update the GIO transport state and notify consumers
 * @gio: GIO device
 * @state: new transport state
 *
 * May be called from atomic context. State updates and notifications are
 * serialized by an internal lock, so notifications are delivered in the same
 * order as the state changes. Notifier callbacks run with that lock held (and
 * possibly the caller's locks too), in atomic context with interrupts disabled.
 * They must not sleep, call back into pmic_gio_set_state(), register notifiers,
 * or access GIO registers, which could deadlock against the transport lock.
 * Callbacks should only schedule work or record the new state.
 */
void pmic_gio_set_state(struct pmic_gio_device *gio, enum pmic_gio_state state)
{
	bool online;

	if (!gio)
		return;

	online = state == PMIC_GIO_STATE_UP;

	guard(spinlock_irqsave)(&gio->state_lock);

	if (gio->online == online)
		return;

	WRITE_ONCE(gio->online, online);
	atomic_notifier_call_chain(&gio->state_notifiers, state, gio);
}
EXPORT_SYMBOL_GPL(pmic_gio_set_state);

bool pmic_gio_is_online(struct device *dev)
{
	struct pmic_gio_device *gio;

	if (!dev)
		return false;

	gio = dev_get_platdata(dev);

	return gio && READ_ONCE(gio->online);
}
EXPORT_SYMBOL_GPL(pmic_gio_is_online);

static void pmic_gio_unregister_notifier(void *data)
{
	struct pmic_gio_notifier *notifier = data;

	atomic_notifier_chain_unregister(&notifier->gio->state_notifiers, notifier->nb);
}

/**
 * devm_pmic_gio_register_notifier - register a GIO state notifier
 * @dev: GIO consumer device
 * @nb: notifier block to register
 *
 * State notifier callbacks run in atomic context with interrupts disabled. See
 * pmic_gio_set_state() for what they must not do.
 *
 * Registration is serialized against state updates: a consumer either receives
 * the notification for a transition, or observes its result through
 * pmic_gio_is_online() once this function returns. Consumers should therefore
 * check pmic_gio_is_online() after registering to learn the current state.
 * A consumer may observe the new state there and still receive the callback for
 * the same transition, so handlers must be idempotent.
 *
 * Return: 0 on success or a negative error code on failure.
 */
int devm_pmic_gio_register_notifier(struct device *dev, struct notifier_block *nb)
{
	struct pmic_gio_notifier *notifier;
	struct pmic_gio_device *gio;
	int ret;

	if (!dev || !nb)
		return -EINVAL;

	gio = dev_get_platdata(dev);
	if (!gio)
		return -ENODEV;

	notifier = devm_kzalloc(dev, sizeof(*notifier), GFP_KERNEL);
	if (!notifier)
		return -ENOMEM;

	notifier->gio = gio;
	notifier->nb = nb;

	scoped_guard(spinlock_irqsave, &gio->state_lock)
		ret = atomic_notifier_chain_register(&gio->state_notifiers, nb);
	if (ret)
		return ret;

	return devm_add_action_or_reset(dev, pmic_gio_unregister_notifier, notifier);
}
EXPORT_SYMBOL_GPL(devm_pmic_gio_register_notifier);

/**
 * pmic_gio_irq_find - map a GIO alert to a Linux IRQ
 * @dev: GIO consumer device
 * @peripheral_id: GIO peripheral identifier
 * @alert_id: alert identifier within the peripheral
 *
 * Maps a given (@peripheral_id, @alert_id) pair to the Linux IRQ associated
 * with the consumer's GIO auxiliary parent, for example:
 *
 *	virq = pmic_gio_irq_find(dev, GIO_USBC_PERIPHERAL_ID,
 *				 GIO_ALERT_USBC_UCSI_CCI);
 *
 * Return: A Linux IRQ number on success or a negative error code on failure.
 */
int pmic_gio_irq_find(struct device *dev, u8 peripheral_id, u8 alert_id)
{
	struct irq_fwspec fwspec = {};
	int virq;

	if (!dev || !dev->parent)
		return -EINVAL;

	fwspec.fwnode = dev_fwnode(dev->parent);
	if (!fwspec.fwnode)
		return -ENODEV;

	fwspec.param_count = 2;
	fwspec.param[0] = peripheral_id;
	fwspec.param[1] = alert_id;

	virq = irq_create_fwspec_mapping(&fwspec);

	return virq ?: -EINVAL;
}
EXPORT_SYMBOL_GPL(pmic_gio_irq_find);

/**
 * pmic_gio_irq_get_payload - copy the payload of the last alert on a GIO IRQ
 * @irq: Linux IRQ number obtained from pmic_gio_irq_find()
 * @payload: buffer receiving the payload
 * @payload_size: size of @payload in bytes, at least PMIC_GIO_ALERT_PAYLOAD_SIZE
 *
 * Takes a mutex, so it must be called from sleepable context (for example a
 * threaded IRQ handler), not from hard IRQ or atomic context.
 *
 * Return: 0 on success, -EINVAL if @irq is not a GIO IRQ or @payload is NULL,
 * -EMSGSIZE if @payload_size is too small.
 */
int pmic_gio_irq_get_payload(unsigned int irq, void *payload, size_t payload_size)
{
	struct irq_data *irq_data = irq_get_irq_data(irq);
	struct pmic_gio_irq_chip_data *data;
	irq_hw_number_t hwirq;

	if (!irq_data || irq_data->chip != &pmic_gio_irq_chip_ops || !payload)
		return -EINVAL;

	if (payload_size < PMIC_GIO_ALERT_PAYLOAD_SIZE)
		return -EMSGSIZE;

	data = irq_data->chip_data;
	hwirq = irqd_to_hwirq(irq_data);
	if (hwirq >= data->chip->num_irqs)
		return -EINVAL;

	guard(mutex)(&data->alerts[hwirq].data_lock);
	memcpy(payload, data->alerts[hwirq].payload, PMIC_GIO_ALERT_PAYLOAD_SIZE);

	return 0;
}
EXPORT_SYMBOL_GPL(pmic_gio_irq_get_payload);

/**
 * devm_pmic_gio_add_consumer - create a consumer auxiliary device
 * @gio: GIO device returned by devm_pmic_gio_register()
 * @name: auxiliary device name (matched by the consumer's id table)
 *
 * The device is devm-managed against the GIO transport device and is removed
 * when that device is unbound.
 *
 * Return: the auxiliary device on success or an ERR_PTR() on failure.
 */
struct auxiliary_device *
devm_pmic_gio_add_consumer(struct pmic_gio_device *gio, const char *name)
{
	struct auxiliary_device *aux;

	aux = devm_auxiliary_device_create(gio->dev, name, gio);
	if (!aux)
		return ERR_PTR(-ENODEV);

	return aux;
}
EXPORT_SYMBOL_GPL(devm_pmic_gio_add_consumer);

/**
 * pmic_gio_handle_alert - dispatch a GIO alert to its IRQ handler
 * @gio: GIO device receiving the alert
 * @peripheral_id: GIO peripheral identifier
 * @alert_id: alert identifier within the peripheral
 * @payload: alert payload
 *
 * The transport layer calls this function when a GIO alert arrives. This
 * function may sleep and must be called from sleepable context.
 */
void pmic_gio_handle_alert(struct pmic_gio_device *gio,
			   u8 peripheral_id, u8 alert_id,
			   const void *payload)
{
	struct pmic_gio_irq_chip_data *data = gio->chip_data;
	struct pmic_gio_alert_data *alert;
	irq_hw_number_t hwirq;
	int virq;

	if (!payload || !READ_ONCE(gio->online))
		return;

	dev_dbg(gio->dev,
		"GIO alert: peripheral_id=0x%02x alert_id=0x%02x payload=%*ph\n",
		peripheral_id, alert_id, PMIC_GIO_ALERT_PAYLOAD_SIZE, payload);

	if (gio->ops->handle_alert &&
	    gio->ops->handle_alert(gio, peripheral_id, alert_id, payload))
		return;

	if (pmic_gio_irq_to_hwirq(data->chip, peripheral_id, alert_id, &hwirq))
		return;

	virq = irq_find_mapping(data->domain, hwirq);
	if (!virq)
		return;

	alert = &data->alerts[hwirq];
	guard(mutex)(&alert->dispatch_lock);

	scoped_guard(mutex, &alert->data_lock)
		memcpy(alert->payload, payload, PMIC_GIO_ALERT_PAYLOAD_SIZE);

	handle_nested_irq(virq);
}
EXPORT_SYMBOL_GPL(pmic_gio_handle_alert);

MODULE_DESCRIPTION("Qualcomm PMIC GIO common driver");
MODULE_LICENSE("GPL");
