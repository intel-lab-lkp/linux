# SPDX-License-Identifier: GPL-2.0-only
ccflags-y += -I $(src)/../include

obj-$(CONFIG_BCM4323X) += bcm4323x.o
bcm4323x-y := bcm4323x_core.o bcm4323x_mac.o bcm4323x_tx.o bcm4323x_rx.o
bcm4323x-$(CONFIG_MAC80211_LEDS) += bcm4323x_led.o
