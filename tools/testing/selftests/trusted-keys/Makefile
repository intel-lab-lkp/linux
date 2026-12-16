# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 Opinsys Oy

CFLAGS += -Wall -Wextra $(KHDR_INCLUDES)
LDLIBS += -lcrypto
TEST_GEN_PROGS := validate
LOCAL_HDRS := dm-crypt.h evm.h keys.h lifecycle.h policy.h

include ../lib.mk

$(OUTPUT)/validate: dm-crypt.c evm.c keys.c lifecycle.c policy.c
