# SPDX-License-Identifier: GPL-2.0+

CFLAGS += -O2 -Wall -g -I./ $(KHDR_INCLUDES)
LDLIBS += -lpthread

TEST_GEN_PROGS := deadline_switch_test deadline_rebuild_test deadline_bw_test

LOCAL_HDRS += deadline_util.h

include ../../lib.mk
