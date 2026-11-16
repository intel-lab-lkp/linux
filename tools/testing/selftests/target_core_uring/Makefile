# SPDX-License-Identifier: GPL-2.0
CFLAGS += -O2 -Wall -D_GNU_SOURCE $(KHDR_INCLUDES)
LDLIBS += -luring -lpthread

TEST_PROGS := tcmur_test.sh
TEST_GEN_PROGS_EXTENDED := tcmur_server

include ../lib.mk
