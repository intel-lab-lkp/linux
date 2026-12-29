# SPDX-License-Identifier: GPL-2.0
#
# Makefile for the LEAPRAID drivers.
#

CONTEXT_ANALYSIS := y

obj-$(CONFIG_SCSI_LEAPRAID) += leapraid.o
leapraid-objs += leapraid_func.o \
		leapraid_os.o \
		leapraid_transport.o \
		leapraid_app.o
