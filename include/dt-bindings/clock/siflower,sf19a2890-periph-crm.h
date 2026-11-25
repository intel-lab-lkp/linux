/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause) */
#ifndef __DT_BINDINGS_CLOCK_SIFLOWER_SF19A2890_PERIPH_CRM_H
#define __DT_BINDINGS_CLOCK_SIFLOWER_SF19A2890_PERIPH_CRM_H

/* siflower,sf19a2890-gmac-crm */
#define CLK_GMAC_BUS		0
#define CLK_GMAC_REG		1
#define CLK_GMAC_TX_REF		2
#define CLK_GMAC_TSU		3

#define RST_GMAC		0

/* siflower,sf19a2890-gpio-crm */
#define CLK_GPIO		0

#define RST_GPIO		0

/* siflower,sf19a2890-i2c-crm */
#define CLK_I2C			0

#define RST_I2C			0

/* siflower,sf19a2890-pwm-crm */
#define CLK_PWM			0

#define RST_PWM			0

/* siflower,sf19a2890-rf-crm */
#define CLK_RF_TEST		0
#define CLK_RF_AXIS		1
#define CLK_RF_BOOT		2
#define CLK_RF_LP		3

#define RST_RF			0

/* siflower,sf19a2890-spi-crm */
#define CLK_SPI_APB		0
#define CLK_SPI_SSP		1

#define RST_SPI			0

/* siflower,sf19a2890-timer-crm */
#define CLK_TIMER		0

#define RST_TIMER		0

/* siflower,sf19a2890-uart-crm */
#define CLK_UART0_APB		0
#define CLK_UART1_APB		1
#define CLK_UART2_APB		2
#define CLK_UART0		3
#define CLK_UART1		4
#define CLK_UART2		5

#define RST_UART0		0
#define RST_UART1		1
#define RST_UART2		2

/* siflower,sf19a2890-usb-crm */
#define CLK_USB			0
#define CLK_USB_AXIM		1
#define CLK_USB_PHY_REF		2

#define RST_USB			0
#define RST_USB_PHY_POR		1
#define RST_USB_PHY		2

/* siflower,sf19a2890-wdt-crm */
#define CLK_WDT			0

#define RST_WDT			0

/* siflower,sf19a2890-wlan24-crm */
#define CLK_WLAN24_AXIS		0
#define CLK_WLAN24_AXIM		1
#define CLK_WLAN24_PLF		2

#define RST_WLAN24		0

/* siflower,sf19a2890-wlan5-crm */
#define CLK_WLAN5_AXIS		0
#define CLK_WLAN5_AXIM		1
#define CLK_WLAN5_PLF		2

#define RST_WLAN5		0

#endif /* __DT_BINDINGS_CLOCK_SIFLOWER_SF19A2890_PERIPH_CRM_H */
