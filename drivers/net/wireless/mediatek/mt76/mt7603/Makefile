# SPDX-License-Identifier: BSD-3-Clause-Clear
obj-$(CONFIG_MT7603_COMMON) += mt7603-common.o
obj-$(CONFIG_MT7603E) += mt7603e.o
obj-$(CONFIG_MT7603U) += mt7603u.o

mt7603-common-y := \
	main.o init.o mcu.o core.o dma.o mac.o \
	eeprom.o beacon.o debugfs.o

mt7603e-y := pci.o soc.o
mt7603u-y := usb.o
