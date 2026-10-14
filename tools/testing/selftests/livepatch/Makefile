# SPDX-License-Identifier: GPL-2.0

ifndef KDIR
LIVEPATCH_OBJTREE := $(firstword $(O) $(KBUILD_OUTPUT))
ifneq ($(and $(LIVEPATCH_OBJTREE),$(wildcard $(LIVEPATCH_OBJTREE)/Module.symvers)),)
KDIR := $(LIVEPATCH_OBJTREE)
else ifneq ($(wildcard ../../../../Module.symvers),)
KDIR := ../../../..
else
KDIR := /lib/modules/$(shell uname -r)/build
endif
endif
override KDIR := $(abspath $(KDIR))
export KDIR

LIVEPATCH_CONFIG := $(shell if [ -r "$(KDIR)/.config" ]; then \
	grep -qx 'CONFIG_LIVEPATCH=y' "$(KDIR)/.config" && echo y || echo n; fi)

TEST_GEN_FILES := test_klp-call_getpid
ifneq ($(LIVEPATCH_CONFIG),n)
TEST_GEN_MODS_DIR := test_modules
endif
TEST_PROGS_EXTENDED := functions.sh
TEST_PROGS := \
	test-livepatch.sh \
	test-callbacks.sh \
	test-shadow-vars.sh \
	test-state.sh \
	test-ftrace.sh \
	test-sysfs.sh \
	test-syscall.sh \
	test-kprobe.sh

TEST_FILES := settings

include ../lib.mk

ifeq ($(LIVEPATCH_CONFIG),n)
clean: clean_livepatch_mods

clean_livepatch_mods:
	$(Q)$(MAKE) -C test_modules clean

.PHONY: clean_livepatch_mods
endif
