# SPDX-License-Identifier: GPL-2.0-or-later

CFLAGS += -Wall -O2 -g $(KHDR_INCLUDES)

TEST_GEN_PROGS := test_syncfs
TEST_GEN_PROGS += write_extend_eof_test
TEST_GEN_PROGS += unlink_reval_test
TEST_GEN_PROGS += revive_removed_dir_test
TEST_GEN_PROGS += invalidate_reval_test
TEST_GEN_PROGS += atomic_open_test
TEST_GEN_PROGS += writeback_short_write_test

include ../../lib.mk

$(OUTPUT)/atomic_open_test: LDLIBS += -lpthread
$(OUTPUT)/write_extend_eof_test: LDLIBS += -lpthread
$(OUTPUT)/unlink_reval_test: LDLIBS += -lpthread
$(OUTPUT)/revive_removed_dir_test: LDLIBS += -lpthread
$(OUTPUT)/invalidate_reval_test: LDLIBS += -lpthread
$(OUTPUT)/writeback_short_write_test: LDLIBS += -lpthread

PKG_CONFIG ?= pkg-config

VAR_CFLAGS := $(shell $(PKG_CONFIG) fuse3 --cflags 2>/dev/null)
ifeq ($(VAR_CFLAGS),)
VAR_CFLAGS := -D_FILE_OFFSET_BITS=64 -I/usr/include/fuse3
endif

VAR_LDLIBS := $(shell $(PKG_CONFIG) fuse3 --libs 2>/dev/null)
ifeq ($(VAR_LDLIBS),)
VAR_LDLIBS := -lfuse3 -pthread
endif

# These tests require a usable libfuse3 for the target compiler.
FUSE3_PROGS := $(addprefix $(OUTPUT)/,fusectl_test fuse_acl_cache_test \
		fuse_symlink_cache_test fuse_readdir_cache_test \
		fuse_readdir_long_name_test)
FUSE3_FILES := $(OUTPUT)/fuse_mnt
FUSE3_TARGETS := $(FUSE3_PROGS) $(FUSE3_FILES)

HAVE_LIBFUSE3 := $(shell printf '%s\n' \
	'_Static_assert(FUSE_MAJOR_VERSION == 3, "requires libfuse3");' \
	'int main(int argc, char **argv) {' \
	'  struct fuse_operations ops = { 0 };' \
	'  return fuse_main(argc, argv, &ops, 0); }' | \
	$(CC) $(CFLAGS) $(CPPFLAGS) $(VAR_CFLAGS) $(LDFLAGS) \
	-DFUSE_USE_VERSION=31 -include fuse.h -x c - \
	$(VAR_LDLIBS) -o /dev/null >/dev/null 2>&1 && echo y)

ifeq ($(HAVE_LIBFUSE3),y)
TEST_GEN_PROGS += $(FUSE3_PROGS)
TEST_GEN_FILES += $(FUSE3_FILES)
all: $(FUSE3_TARGETS)
else
all: skip-libfuse3

.PHONY: skip-libfuse3
skip-libfuse3:
@echo "fuse: skipping tests that require libfuse3"
endif

$(FUSE3_TARGETS): CFLAGS += $(VAR_CFLAGS)
$(FUSE3_TARGETS): LDLIBS += $(VAR_LDLIBS)

$(OUTPUT)/fuse_acl_cache_test: fuse_common.c fuse_acl_cache_test.c
$(OUTPUT)/fuse_symlink_cache_test: fuse_common.c fuse_symlink_cache_test.c
$(OUTPUT)/fuse_readdir_cache_test: fuse_common.c fuse_readdir_cache_test.c
$(OUTPUT)/fuse_readdir_long_name_test: fuse_common.c fuse_readdir_long_name_test.c

EXTRA_CLEAN := fuse_common.o $(FUSE3_TARGETS)
