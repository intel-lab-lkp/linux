# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 Opinsys Oy

CFLAGS += -Wall -Wextra $(KHDR_INCLUDES)
LDLIBS += -lcrypto

# Use the target headers selected by lib.mk, including for cross builds.
HAVE_OPENSSL3 = $(shell $(CC) $(CPPFLAGS) $(CFLAGS) $(USERCFLAGS) \
	-include openssl/crypto.h -E -x c /dev/null 2>/dev/null | \
	grep -w OPENSSL_hexstr2buf_ex)
TEST_GEN_PROGS = $(if $(HAVE_OPENSSL3),validate,\
	$(warning Skipping trusted-keys: OpenSSL 3.0+ required))
LOCAL_HDRS := dm-crypt.h evm.h keys.h lifecycle.h policy.h

include ../lib.mk

$(OUTPUT)/validate: dm-crypt.c evm.c keys.c lifecycle.c policy.c
