# SPDX-License-Identifier: GPL-2.0
CFLAGS += -Wall -O2 -g -pthread $(KHDR_INCLUDES)

TEST_GEN_PROGS := $(patsubst %.c,%,$(wildcard *.c))
LOCAL_HDRS += ofd_seals_test.h sock_util.h ../filesystems/wrappers.h

include ../lib.mk
