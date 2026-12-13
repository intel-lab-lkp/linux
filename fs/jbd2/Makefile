# SPDX-License-Identifier: GPL-2.0-only
#
# Makefile for the linux journaling routines.
#

obj-$(CONFIG_JBD2) += jbd2.o

jbd2-objs := transaction.o commit.o recovery.o checkpoint.o revoke.o journal.o

jbd2-test-objs := jbd2-test-lib.o journal-test.o revoke-test.o \
		  recovery-test.o checkpoint-test.o transaction-test.o \
		  commit-test.o
obj-$(CONFIG_JBD2_KUNIT_TESTS) += jbd2-test.o

ifdef CONFIG_GCOV_PROFILE_JBD2
GCOV_PROFILE_transaction.o := y
GCOV_PROFILE_commit.o      := y
GCOV_PROFILE_recovery.o    := y
GCOV_PROFILE_checkpoint.o  := y
GCOV_PROFILE_revoke.o      := y
GCOV_PROFILE_journal.o     := y
endif

# Standalone convenience target for UML KUnit GCOV coverage reports.
# Usage: make -C fs/jbd2 kunit-gcov [JBD2_GCOV_BUILD_DIR=/tmp/kunit-jbd2-gcov]
KSRC ?= $(abspath ../..)
JBD2_GCOV_BUILD_DIR ?= $(KSRC)/.kunit-jbd2-gcov
JBD2_GCOV_BUILD_ABSPATH := $(abspath $(JBD2_GCOV_BUILD_DIR))
JBD2_GCOV_MAKE_OPTS ?=
JBD2_LCOV_OPTS ?= --branch-coverage --ignore-errors inconsistent,inconsistent
JBD2_GENHTML_OPTS ?= --branch-coverage --ignore-errors inconsistent,inconsistent,missing

.PHONY: kunit-gcov
kunit-gcov:
	rm -f $(JBD2_GCOV_BUILD_ABSPATH)/fs/jbd2/*.gcda
	$(KSRC)/tools/testing/kunit/kunit.py run \
		--kunitconfig=$(KSRC)/fs/jbd2/.kunitconfig \
		--kunitconfig=$(KSRC)/tools/testing/kunit/configs/coverage_uml.config \
		--build_dir=$(JBD2_GCOV_BUILD_ABSPATH) \
		$(addprefix --make_options=,$(JBD2_GCOV_MAKE_OPTS)) \
		--jobs=$$(nproc)
	lcov $(JBD2_LCOV_OPTS) --capture --directory $(JBD2_GCOV_BUILD_ABSPATH)/fs/jbd2 \
		--base-directory $(KSRC) \
		--output-file $(JBD2_GCOV_BUILD_ABSPATH)/jbd2-raw.info
	lcov $(JBD2_LCOV_OPTS) --extract $(JBD2_GCOV_BUILD_ABSPATH)/jbd2-raw.info \
		'*/fs/jbd2/journal.c' '*/fs/jbd2/transaction.c' \
		'*/fs/jbd2/commit.c' '*/fs/jbd2/checkpoint.c' \
		'*/fs/jbd2/revoke.c' '*/fs/jbd2/recovery.c' \
		--output-file $(JBD2_GCOV_BUILD_ABSPATH)/jbd2.info
	lcov $(JBD2_LCOV_OPTS) --summary $(JBD2_GCOV_BUILD_ABSPATH)/jbd2.info
	genhtml $(JBD2_GENHTML_OPTS) --output-directory $(JBD2_GCOV_BUILD_ABSPATH)/html \
		$(JBD2_GCOV_BUILD_ABSPATH)/ext4.info $(JBD2_GCOV_BUILD_ABSPATH)/jbd2.info
