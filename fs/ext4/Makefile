# SPDX-License-Identifier: GPL-2.0
#
# Makefile for the linux ext4-filesystem routines.
#

obj-$(CONFIG_EXT4_FS) += ext4.o

ext4-y	:= balloc.o bitmap.o block_validity.o dir.o ext4_jbd2.o extents.o \
		extents_status.o file.o fsmap.o fsync.o hash.o ialloc.o \
		indirect.o inline.o inode.o ioctl.o mballoc.o migrate.o \
		mmp.o move_extent.o namei.o page-io.o readpage.o resize.o \
		super.o symlink.o sysfs.o xattr.o xattr_hurd.o xattr_trusted.o \
		xattr_user.o fast_commit.o orphan.o

ext4-$(CONFIG_EXT4_FS_POSIX_ACL)	+= acl.o
ext4-$(CONFIG_EXT4_FS_SECURITY)		+= xattr_security.o
ext4-test-objs				+= inode-test.o mballoc-test.o \
					   extents-test.o hash-test.o \
					   extents_status-test.o xattr-test.o \
					   namei-test.o inline-test.o \
					   fast_commit-test.o ialloc-test.o \
					   balloc-test.o orphan-test.o \
					   block_validity-test.o super-test.o \
					   sysfs-test.o ioctl-test.o \
					   resize-test.o migrate-test.o \
					   indirect-test.o fsmap-test.o \
					   move_extent-test.o mmp-test.o \
					   dir-test.o
obj-$(CONFIG_EXT4_KUNIT_TESTS)		+= ext4-test.o
ext4-$(CONFIG_FS_VERITY)		+= verity.o
ext4-$(CONFIG_FS_ENCRYPTION)		+= crypto.o

# Standalone convenience target for UML KUnit GCOV coverage reports.
# Usage: make -C fs/ext4 kunit-gcov [EXT4_GCOV_BUILD_DIR=/tmp/kunit-ext4-gcov]
KSRC ?= $(abspath ../..)
EXT4_GCOV_BUILD_DIR ?= $(KSRC)/.kunit-ext4-gcov
EXT4_GCOV_BUILD_ABSPATH := $(abspath $(EXT4_GCOV_BUILD_DIR))
EXT4_GCOV_MAKE_OPTS ?=
EXT4_LCOV_OPTS ?= --branch-coverage --ignore-errors inconsistent,inconsistent
EXT4_GENHTML_OPTS ?= --branch-coverage --ignore-errors inconsistent,inconsistent,missing

.PHONY: kunit-gcov
kunit-gcov:
	rm -f $(EXT4_GCOV_BUILD_ABSPATH)/fs/ext4/*.gcda
	$(KSRC)/tools/testing/kunit/kunit.py run \
		--kunitconfig=$(KSRC)/fs/ext4/.kunitconfig \
		--kunitconfig=$(KSRC)/tools/testing/kunit/configs/coverage_uml.config \
		--build_dir=$(EXT4_GCOV_BUILD_ABSPATH) \
		$(addprefix --make_options=,$(EXT4_GCOV_MAKE_OPTS)) \
		--jobs=$$(nproc)
	lcov $(EXT4_LCOV_OPTS) --capture --directory $(EXT4_GCOV_BUILD_ABSPATH)/fs/ext4 \
		--base-directory $(KSRC) \
		--output-file $(EXT4_GCOV_BUILD_ABSPATH)/ext4-raw.info
	lcov $(EXT4_LCOV_OPTS) --extract $(EXT4_GCOV_BUILD_ABSPATH)/ext4-raw.info \
		'*/fs/ext4/*.c' \
		--output-file $(EXT4_GCOV_BUILD_ABSPATH)/ext4-all.info
	lcov $(EXT4_LCOV_OPTS) --remove $(EXT4_GCOV_BUILD_ABSPATH)/ext4-all.info \
		'*/fs/ext4/*-test.c' \
		--output-file $(EXT4_GCOV_BUILD_ABSPATH)/ext4.info
	lcov $(EXT4_LCOV_OPTS) --summary $(EXT4_GCOV_BUILD_ABSPATH)/ext4.info
	genhtml $(EXT4_GENHTML_OPTS) --output-directory $(EXT4_GCOV_BUILD_ABSPATH)/html \
		$(EXT4_GCOV_BUILD_ABSPATH)/ext4.info $(EXT4_GCOV_BUILD_ABSPATH)/jbd2.info
