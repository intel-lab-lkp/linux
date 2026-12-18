# SPDX-License-Identifier: GPL-2.0
# Copyright (c) 2026 Meta Platforms, Inc. and affiliates
# Copyright (c) 2026 Breno Leitao <leitao@debian.org>

CFLAGS += -O2 -Wall -pthread $(KHDR_INCLUDES)

TEST_GEN_PROGS := pipe_bench pipe_fault pipe_fuse pipe_integrity pipe_splice_users
LOCAL_HDRS += pipe_util.h
LOCAL_HDRS += fuse_stall.h

include ../lib.mk

$(OUTPUT)/pipe_bench: CFLAGS += -Wextra
