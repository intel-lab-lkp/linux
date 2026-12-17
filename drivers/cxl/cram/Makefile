# SPDX-License-Identifier: GPL-2.0
ccflags-y += -I$(srctree)/drivers/cxl

obj-$(CONFIG_CXL_CRAM) += cxl_cram.o
obj-$(CONFIG_CXL_CRAM_VENDOR_TEST) += cram_test.o

cxl_cram-y := cram.o credit.o node.o vendor.o
