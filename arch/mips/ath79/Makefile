# SPDX-License-Identifier: GPL-2.0-only
#
# Makefile for the Atheros AR71XX/AR724X/AR913X specific parts of the kernel
#
# Copyright (C) 2008-2011 Gabor Juhos <juhosg@openwrt.org>
# Copyright (C) 2008 Imre Kaloz <kaloz@openwrt.org>
#

obj-y	:= prom.o setup.o common.o

# replaced by the clk-ath79 driver
obj-$(if $(CONFIG_COMMON_CLK_ATH79),,y) += clock.o

obj-$(CONFIG_EARLY_PRINTK)		+= early_printk.o
