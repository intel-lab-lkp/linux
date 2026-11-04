# SPDX-License-Identifier: GPL-2.0

top_srcdir = ../../../../..

CFLAGS += -Wall -Wl,--no-as-needed -O2 -g -I$(top_srcdir)/usr/include $(KHDR_INCLUDES)

LOCAL_HDRS := j1939_tests.h

TEST_PROGS := \
	test_j1939_addr.sh \
	test_j1939_base.sh \
	test_j1939_multi.sh \
	test_j1939_opts.sh \
	test_j1939_wire.sh \
	test_raw_filter.sh \
# end of TEST_PROGS

TEST_FILES := j1939_lib.sh

TEST_INCLUDES := ../lib.sh $(wildcard ../lib/sh/*.sh)

# each .sh in TEST_PROGS runs the binary of the same name
TEST_GEN_FILES := $(TEST_PROGS:.sh=)

include ../../lib.mk
