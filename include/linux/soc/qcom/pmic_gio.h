/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#ifndef __SOC_QCOM_PMIC_GIO_H__
#define __SOC_QCOM_PMIC_GIO_H__

#include <linux/auxiliary_bus.h>
#include <linux/err.h>
#include <linux/kconfig.h>
#include <linux/notifier.h>
#include <linux/types.h>

/* Native access granularity of the GIO regmap: bytes per register. */
#define PMIC_GIO_REG_GRANULARITY	4
#define PMIC_GIO_ALERT_PAYLOAD_SIZE	16

/* GIO peripherals id */
#define GIO_CORE_PERIPHERAL_ID	0x00
#define GIO_BATT_PERIPHERAL_ID	0x01
#define GIO_USBC_PERIPHERAL_ID	0x02
#define GIO_SVC_PERIPHERAL_ID	0x03
#define GIO_OEM_PERIPHERAL_ID	0x0C

/* GIO Alert IDs in each peripherals */
#define GIO_ALERT_BATT_STATUS_CHANGE			0x80
#define GIO_ALERT_BATT_INFO_CHANGE			0x81
#define GIO_ALERT_BATT_MAINTENANCE_STATUS_CHANGE	0x82
#define GIO_ALERT_BATT_POWER_STATE_CHANGE		0x83
#define GIO_ALERT_BATT_POWER_SOURCE_INFO_CHANGE		0x90

#define GIO_ALERT_USBC_UCSI_CCI				0x80
#define GIO_ALERT_USBC_PAN				0x40

#define GIO_ALERT_SVC_POWER_OK_CHANGED			0x01
#define GIO_ALERT_SVC_SHUTDOWN				0x02
#define GIO_ALERT_SVC_RESET				0x03

#define GIO_ALERT_OEM_OP_NOTIFY				0x80

struct device;
struct regmap;

struct pmic_gio_device;

enum pmic_gio_state {
	PMIC_GIO_STATE_DOWN,
	PMIC_GIO_STATE_UP,
};

/*
 * struct pmic_gio_device_ops - transport callbacks for a GIO device
 * @read: read @val_size bytes starting at @reg
 * @write: write @val_size bytes starting at @reg
 * @handle_alert: optional hook letting the transport intercept an alert
 *	before it is dispatched through the irqchip, with direct access to
 *	the transport-defined alert @payload. Returns true if the alert was
 *	fully handled and no further (irqchip) dispatch is wanted.
 */
struct pmic_gio_device_ops {
	int (*read)(struct pmic_gio_device *gio, unsigned int reg, void *val, size_t val_size);
	int (*write)(struct pmic_gio_device *gio, unsigned int reg, const void *val,
		     size_t val_size);
	bool (*handle_alert)(struct pmic_gio_device *gio, u8 peripheral_id, u8 alert_id,
			     const void *payload);
};

struct pmic_gio_irq_chip_data;

struct pmic_gio_device {
	struct device *dev;
	const struct pmic_gio_device_ops *ops;
	void *drvdata;

	struct regmap *regmap;
	struct pmic_gio_irq_chip_data *chip_data;
	struct atomic_notifier_head state_notifiers;
	bool online;
};

struct pmic_gio_irq {
	u8 peripheral_id;
	u8 alert_id;
};

struct pmic_gio_irq_chip {
	const struct pmic_gio_irq *irqs;
	int num_irqs;
};

#if IS_REACHABLE(CONFIG_QCOM_PMIC_GIO)
struct pmic_gio_device *devm_pmic_gio_register(struct device *dev,
					       const struct pmic_gio_device_ops *ops,
					       void *drvdata);
struct auxiliary_device *
devm_pmic_gio_add_consumer(struct pmic_gio_device *gio, const char *name);
void pmic_gio_set_state(struct pmic_gio_device *gio, enum pmic_gio_state state);
bool pmic_gio_is_online(struct device *dev);
int devm_pmic_gio_register_notifier(struct device *dev, struct notifier_block *nb);
int pmic_gio_irq_find(struct device *dev, u8 peripheral_id, u8 alert_id);
void pmic_gio_handle_alert(struct pmic_gio_device *gio, u8 peripheral_id, u8 alert_id,
			   const void *payload);
int pmic_gio_irq_get_payload(unsigned int irq, void *payload,
			     size_t payload_size);
#else
static inline struct pmic_gio_device *devm_pmic_gio_register(struct device *dev,
							     const struct pmic_gio_device_ops *ops,
							     void *drvdata)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static inline struct auxiliary_device *
devm_pmic_gio_add_consumer(struct pmic_gio_device *gio, const char *name)
{
	return NULL;
}

static inline void pmic_gio_set_state(struct pmic_gio_device *gio,
				      enum pmic_gio_state state)
{
}

static inline bool pmic_gio_is_online(struct device *dev)
{
	return false;
}

static inline int devm_pmic_gio_register_notifier(struct device *dev,
						  struct notifier_block *nb)
{
	return -EOPNOTSUPP;
}

static inline int pmic_gio_irq_find(struct device *dev, u8 peripheral_id,
				    u8 alert_id)
{
	return -EOPNOTSUPP;
}

static inline int pmic_gio_irq_get_payload(unsigned int irq, void *payload,
					   size_t payload_size)
{
	return -EOPNOTSUPP;
}

static inline void pmic_gio_handle_alert(struct pmic_gio_device *gio, u8 peripheral_id,
					 u8 alert_id, const void *payload)
{
}
#endif

#endif
