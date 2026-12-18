# SPDX-License-Identifier: GPL-2.0
CFLAGS += -O2 -Wall -pthread $(KHDR_INCLUDES)

TEST_PROGS := default_file_splice_read.sh short_splice_read.sh
TEST_GEN_PROGS := splice_file splice_sink splice_socket
TEST_GEN_PROGS_EXTENDED := default_file_splice_read splice_read
LOCAL_HDRS += ../pipe/pipe_util.h

include ../lib.mk
