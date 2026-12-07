# SPDX-License-Identifier: GPL-2.0

CFLAGS += -I$(top_srcdir)/tools/include

TEST_GEN_PROGS := cm_push

include ../../lib.mk

$(OUTPUT)/cm_push: cm_push.c
	$(CC) -static -o $@ $(CFLAGS) $(LDFLAGS) $^
