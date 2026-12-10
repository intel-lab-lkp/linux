# SPDX-License-Identifier: GPL-2.0
top_srcdir := ../../../../..

CFLAGS += $(KHDR_INCLUDES) -Wall -Wextra -Wno-unused-parameter

TEST_PROGS := qrtr.sh

TEST_GEN_PROGS_EXTENDED := \
	qrtr_endpoint \
	qrtr_sock \
# end of TEST_GEN_PROGS_EXTENDED

include ../../lib.mk
