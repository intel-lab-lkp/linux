# SPDX-License-Identifier: GPL-2.0
top_srcdir = ../../../..
include $(top_srcdir)/scripts/subarch.include
ARCH_PROCESSED := $(shell echo $(or $(ARCH),$(SUBARCH)) | sed -e s/i.86/x86/ -e s/x86_64/x86/)

TEST_GEN_PROGS := set-anon-vma-name-test set-process-name
ifeq ($(ARCH_PROCESSED),x86)
TEST_GEN_PROGS += disable-tsc-ctxt-sw-stress-test disable-tsc-on-off-stress-test \
		disable-tsc-test
endif

include ../lib.mk
