# SPDX-License-Identifier: GPL-2.0
include ../scripts/Makefile.include

# ftrace-next install: override GDBINIT_DIR with a directory read at GDB startup.
# The default is a tool-owned directory for explicit sourcing. DESTDIR stages
# installation without changing the runtime destination.
prefix ?= /usr/local
GDBINIT_DIR ?= $(prefix)/libexec/ftrace-next
INSTALL ?= install

all: latency rtla

clean: latency_clean rtla_clean

install: latency_install rtla_install ftrace-next_install

latency:
	$(call descend,latency)

latency_install:
	$(call descend,latency,install)

latency_clean:
	$(call descend,latency,clean)

rtla:
	$(call descend,rtla)

rtla_install:
	$(call descend,rtla,install)

rtla_clean:
	$(call descend,rtla,clean)

ftrace-next_install:
	@test -n "$(GDBINIT_DIR)" || { echo "GDBINIT_DIR must not be empty" >&2; exit 1; }
	$(INSTALL) -d "$(DESTDIR)$(GDBINIT_DIR)"
	$(INSTALL) -m 644 ftrace-next/ftrace-next.py "$(DESTDIR)$(GDBINIT_DIR)/ftrace-next.py"

.PHONY: all install clean latency latency_install latency_clean \
	rtla rtla_install rtla_clean \
	ftrace-next_install
