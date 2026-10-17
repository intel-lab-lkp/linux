# SPDX-License-Identifier: GPL-2.0

TEST_PROGS := \
	test-basic.sh \
	test-dependent-patches.sh \
	test-independent-patches.sh \
	test-cancelling-patches.sh \
	test-new-and-deleted-files.sh \
	test-line-directives.sh \
	test-unsupported-files.sh \
	test-patch-not-applying.sh \
	test-offset-and-fuzz.sh

TEST_PROGS_EXTENDED := functions.sh

# Installed tests run without the source tree, so install klp-build too
TEST_FILES := \
	../../../../../scripts/livepatch/klp-build \
	../../../../../scripts/livepatch/fix-patch-lines

include ../../lib.mk

# Run the tests by hand, with one line of output per test case
tests:
	@./run-tests.sh $(TEST_PROGS)

.PHONY: tests
