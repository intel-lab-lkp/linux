# SPDX-License-Identifier: GPL-2.0

CFLAGS += $(KHDR_INCLUDES)
CFLAGS += -I$(top_srcdir)/tools/include

CFLAGS += -march=rv64gc_zicfilp_zicfiss -fcf-protection=full

# Check for zicfi* extensions needs cross compiler
# which is not set until lib.mk is included
ifeq ($(LLVM)$(CC),cc)
CC := $(CROSS_COMPILE)gcc
endif


CFI_SUPPORTED := $(shell $(CC) $(CFLAGS) -nostdlib -xc /dev/null -o /dev/null > /dev/null 2>&1; echo $$?)

ifeq ($(CFI_SUPPORTED),0)
TEST_GEN_PROGS := cfitests
else
$(shell echo "Toolchain doesn't support CFI, skipping CFI kselftest." >&2)
endif

# $(OUTPUT) is only defined once lib.mk is included, so the build rule
# below must come after the include, not before.
include ../../lib.mk

ifeq ($(CFI_SUPPORTED),0)
$(OUTPUT)/cfitests: cfitests.c shadowstack.c
	$(CC) -o $@ $(CFLAGS) $(LDFLAGS) $^
endif
