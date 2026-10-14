# SPDX-License-Identifier: GPL-2.0

top_srcdir = ../../../../..

CFLAGS += -Wall -Wl,--no-as-needed -O2 -g -I$(top_srcdir)/usr/include $(KHDR_INCLUDES)

LOCAL_HDRS := j1939_tests.h

TEST_PROGS := \
	test_raw_filter.sh \
	test_j1939_base.sh \
	test_j1939_opts.sh \
	test_j1939_addr.sh \
	test_j1939_wire.sh \
	test_j1939_multi.sh \

TEST_FILES := j1939_lib.sh

TEST_GEN_FILES := \
	test_raw_filter \
	test_j1939_base \
	test_j1939_opts \
	test_j1939_addr \
	test_j1939_wire \
	test_j1939_multi \

include ../../lib.mk
