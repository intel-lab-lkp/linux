# SPDX-License-Identifier: GPL-2.0
TARGETS_LIST += acct
TARGETS_LIST += alloc_tag
TARGETS_LIST += alsa
TARGETS_LIST += amd-pstate
TARGETS_LIST += arm64
TARGETS_LIST += bpf
TARGETS_LIST += breakpoints
TARGETS_LIST += cachestat
TARGETS_LIST += capabilities
TARGETS_LIST += cgroup
TARGETS_LIST += clone3
TARGETS_LIST += connector
TARGETS_LIST += core
TARGETS_LIST += cpu-hotplug
TARGETS_LIST += cpufreq
TARGETS_LIST += damon
TARGETS_LIST += dax
TARGETS_LIST += devices/error_logs
TARGETS_LIST += devices/probe
TARGETS_LIST += dmabuf-heaps
TARGETS_LIST += drivers/dma-buf
TARGETS_LIST += drivers/net
TARGETS_LIST += drivers/net/bonding
TARGETS_LIST += drivers/net/netconsole
TARGETS_LIST += drivers/net/team
TARGETS_LIST += drivers/net/virtio_net
TARGETS_LIST += drivers/ntsync
TARGETS_LIST += drivers/platform/x86/intel/ifs
TARGETS_LIST += drivers/s390x/uvdevice
TARGETS_LIST += dt
TARGETS_LIST += efivarfs
TARGETS_LIST += exec
TARGETS_LIST += fchmodat2
TARGETS_LIST += filesystems
TARGETS_LIST += filesystems/binderfs
TARGETS_LIST += filesystems/configfs
TARGETS_LIST += filesystems/empty_mntns
TARGETS_LIST += filesystems/epoll
TARGETS_LIST += filesystems/eventfd
TARGETS_LIST += filesystems/failfs
TARGETS_LIST += filesystems/fat
TARGETS_LIST += filesystems/file_stressor
TARGETS_LIST += filesystems/freeze
TARGETS_LIST += filesystems/fscontext_ns
TARGETS_LIST += filesystems/fsmount_ns
TARGETS_LIST += filesystems/fuse
TARGETS_LIST += filesystems/mntns_unbindable
TARGETS_LIST += filesystems/mount-notify
TARGETS_LIST += filesystems/mount_cycle
TARGETS_LIST += filesystems/move_mount
TARGETS_LIST += filesystems/nsfs
TARGETS_LIST += filesystems/openat2
TARGETS_LIST += filesystems/open_tree_ns
TARGETS_LIST += filesystems/overlayfs
TARGETS_LIST += filesystems/statmount
TARGETS_LIST += filesystems/umount_propagation
TARGETS_LIST += filesystems/xattr
TARGETS_LIST += firmware
TARGETS_LIST += fpu
TARGETS_LIST += ftrace
TARGETS_LIST += futex
TARGETS_LIST += gpio
TARGETS_LIST += hid
TARGETS_LIST += intel_pstate
TARGETS_LIST += iommu
TARGETS_LIST += ipc
TARGETS_LIST += ir
TARGETS_LIST += kcmp
TARGETS_LIST += kexec
TARGETS_LIST += kselftest_harness
TARGETS_LIST += kvm
TARGETS_LIST += landlock
TARGETS_LIST += lib
TARGETS_LIST += livepatch
TARGETS_LIST += liveupdate
TARGETS_LIST += lkdtm
TARGETS_LIST += lsm
TARGETS_LIST += membarrier
TARGETS_LIST += memfd
TARGETS_LIST += memory-hotplug
TARGETS_LIST += mincore
TARGETS_LIST += mm
TARGETS_LIST += mount
TARGETS_LIST += mount_setattr
TARGETS_LIST += move_mount_set_group
TARGETS_LIST += mqueue
TARGETS_LIST += mseal_system_mappings
TARGETS_LIST += nci
TARGETS_LIST += net
TARGETS_LIST += net/af_unix
TARGETS_LIST += net/can
TARGETS_LIST += net/forwarding
TARGETS_LIST += net/hsr
TARGETS_LIST += net/mptcp
TARGETS_LIST += net/netfilter
TARGETS_LIST += net/openvswitch
TARGETS_LIST += net/ovpn
TARGETS_LIST += net/packetdrill
TARGETS_LIST += net/ppp
TARGETS_LIST += net/rds
TARGETS_LIST += net/tcp_ao
TARGETS_LIST += nfsd
TARGETS_LIST += nolibc
TARGETS_LIST += pcie_bwctrl
TARGETS_LIST += pci_endpoint
TARGETS_LIST += perf_events
TARGETS_LIST += pidfd
TARGETS_LIST += pid_namespace
TARGETS_LIST += pipe
TARGETS_LIST += powerpc
TARGETS_LIST += power_supply
TARGETS_LIST += prctl
TARGETS_LIST += proc
TARGETS_LIST += pstore
TARGETS_LIST += ptrace
TARGETS_LIST += rdma
TARGETS_LIST += resctrl
TARGETS_LIST += riscv
TARGETS_LIST += rlimits
TARGETS_LIST += rseq
TARGETS_LIST += rtc
TARGETS_LIST += rust
TARGETS_LIST += sched_ext
TARGETS_LIST += seccomp
TARGETS_LIST += sgx
TARGETS_LIST += signal
TARGETS_LIST += size
TARGETS_LIST += sparc64
TARGETS_LIST += splice
TARGETS_LIST += static_keys
TARGETS_LIST += sync
TARGETS_LIST += syscall_user_dispatch
TARGETS_LIST += sysctl
TARGETS_LIST += tc-testing
TARGETS_LIST += tdx
TARGETS_LIST += thermal/intel/power_floor
TARGETS_LIST += thermal/intel/workload_hint
TARGETS_LIST += timens
ifneq (1, $(quicktest))
TARGETS_LIST += timers
endif
TARGETS_LIST += tmpfs
TARGETS_LIST += tpm2
TARGETS_LIST += tty
TARGETS_LIST += ublk
TARGETS_LIST += uevent
TARGETS_LIST += user_events
TARGETS_LIST += vDSO
TARGETS_LIST += vfio
TARGETS_LIST += x86
TARGETS_LIST += x86/bugs
TARGETS_LIST += zram
#Please keep TARGETS_LIST alphabetically sorted (LC_ALL=C sort -f)
# Run "make quicktest=1 run_tests" or
# "make quicktest=1 kselftest" from top level Makefile

# Build and run all targets unless the user asks for specific ones.
ifeq ($(strip $(TARGETS)),)
TARGETS := $(TARGETS_LIST)
endif

# Expand '*' wildcards in TARGETS, e.g. TARGETS="filesystems/*", against
# TARGETS_LIST.
ifneq ($(findstring *,$(TARGETS)),)
	TMP := $(foreach t,$(TARGETS),\
		$(if $(findstring *,$(t)),\
			$(or $(filter $(subst *,%,$(t)),$(TARGETS_LIST)),\
			     $(error No TARGETS match '$(t)')),\
			$(t)))
	override TARGETS := $(TMP)
endif

TARGETS_HOTPLUG = cpu-hotplug
TARGETS_HOTPLUG += memory-hotplug

# Networking tests want the net/lib target, include it automatically
ifneq ($(filter net drivers/net drivers/net/hw,$(TARGETS)),)
ifeq ($(filter net/lib,$(TARGETS)),)
	INSTALL_DEP_TARGETS := net/lib
endif
endif

# User can optionally provide a TARGETS skiplist. By default we skip
# targets using BPF since it has cutting edge build time dependencies
# which require more effort to install.
SKIP_TARGETS ?= bpf sched_ext
ifneq ($(SKIP_TARGETS),)
	TMP := $(filter-out $(subst *,%,$(SKIP_TARGETS)), $(TARGETS))
	override TARGETS := $(TMP)
endif

# User can set FORCE_TARGETS to 1 to require all targets to be successfully
# built; make will fail if any of the targets cannot be built. If
# FORCE_TARGETS is not set (the default), make will succeed if at least one
# of the targets gets built.
FORCE_TARGETS ?=

# Remember dry runs for the build report before MAKEFLAGS may be cleared.
KSFT_BUILD_REPORT_DRY_RUN := $(strip $(foreach f,n t q,$(findstring $(f),$(firstword -$(MAKEFLAGS)))))
export KSFT_BUILD_REPORT_DRY_RUN

# Clear LDFLAGS and MAKEFLAGS when implicit rules are missing.  This provides
# implicit rules to sub-test Makefiles which avoids build failures in test
# Makefile that don't have explicit build rules.
ifeq (,$(LINK.c))
override LDFLAGS =
override MAKEFLAGS =
endif

# Append kselftest to KBUILD_OUTPUT and O to avoid cluttering
# KBUILD_OUTPUT with selftest objects and headers installed
# by selftests Makefile or lib.mk.
ifdef building_out_of_srctree
override LDFLAGS =
endif

top_srcdir ?= ../../..

ifeq ("$(origin O)", "command line")
  KBUILD_OUTPUT := $(O)
endif

ifneq ($(KBUILD_OUTPUT),)
  # Make's built-in functions such as $(abspath ...), $(realpath ...) cannot
  # expand a shell special character '~'. We use a somewhat tedious way here.
  abs_objtree := $(shell cd $(top_srcdir) && mkdir -p $(KBUILD_OUTPUT) && cd $(KBUILD_OUTPUT) && pwd)
  $(if $(abs_objtree),, \
    $(error failed to create output directory "$(KBUILD_OUTPUT)"))
  # $(realpath ...) resolves symlinks
  abs_objtree := $(realpath $(abs_objtree))
  BUILD := $(abs_objtree)/kselftest
  KHDR_INCLUDES := -isystem ${abs_objtree}/usr/include
else
  BUILD := $(CURDIR)
  abs_srctree := $(shell cd $(top_srcdir) && pwd)
  KHDR_INCLUDES := -isystem ${abs_srctree}/usr/include
  DEFAULT_INSTALL_HDR_PATH := 1
endif

# Prepare for headers install
include $(top_srcdir)/scripts/subarch.include
ARCH           ?= $(SUBARCH)
export BUILD
export KHDR_INCLUDES

# Version of the optional KSFT_BUILD_REPORT format written by these rules.
KSFT_BUILD_REPORT_VERSION := 1
include $(top_srcdir)/tools/testing/selftests/build_report.mk

# set default goal to all, so make without a target runs all, even when
# all isn't the first target in the file.
.DEFAULT_GOAL := all

all:
	@ret=1;							\
	for TARGET in $(TARGETS) $(INSTALL_DEP_TARGETS); do	\
		BUILD_TARGET=$$BUILD/$$TARGET;			\
		mkdir -p $$BUILD_TARGET &&			\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$TARGET	\
				O=$(abs_objtree);		\
		status=$$?;					\
		$(call ksft_record_build_status,all,$$TARGET);	\
		$(if $(FORCE_TARGETS),[ $$status -eq 0 ] || exit $$status;) \
		[ $$status -eq 0 ] && ret=0;			\
	done; exit $$ret;

run_tests: all
	@for TARGET in $(TARGETS); do \
		BUILD_TARGET=$$BUILD/$$TARGET;	\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$TARGET run_tests \
				SRC_PATH=$(shell readlink -e $$(pwd)) \
				OBJ_PATH=$(BUILD)                   \
				O=$(abs_objtree);		    \
	done;

hotplug:
	@for TARGET in $(TARGETS_HOTPLUG); do \
		BUILD_TARGET=$$BUILD/$$TARGET;	\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$TARGET;\
	done;

run_hotplug: hotplug
	@for TARGET in $(TARGETS_HOTPLUG); do \
		BUILD_TARGET=$$BUILD/$$TARGET;	\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$TARGET run_full_test;\
	done;

clean_hotplug:
	@for TARGET in $(TARGETS_HOTPLUG); do \
		BUILD_TARGET=$$BUILD/$$TARGET;	\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$TARGET clean;\
	done;

run_pstore_crash:
	$(MAKE) -C pstore run_crash

# Use $BUILD as the default install root. $BUILD points to the
# right output location for the following cases:
# 1. output_dir=kernel_src
# 2. a separate output directory is specified using O= KBUILD_OUTPUT
# 3. a separate output directory is specified using KBUILD_OUTPUT
# Avoid conflict with INSTALL_PATH set by the main Makefile
#
KSFT_INSTALL_PATH ?= $(BUILD)/kselftest_install
KSFT_INSTALL_PATH := $(abspath $(KSFT_INSTALL_PATH))
# Avoid changing the rest of the logic here and lib.mk.
INSTALL_PATH := $(KSFT_INSTALL_PATH)
ALL_SCRIPT := $(INSTALL_PATH)/run_kselftest.sh
TEST_LIST := $(INSTALL_PATH)/kselftest-list.txt

install: all
ifdef INSTALL_PATH
	@# Ask all targets to install their files
	mkdir -p $(INSTALL_PATH)/kselftest
	install -m 744 kselftest/module.sh $(INSTALL_PATH)/kselftest/
	install -m 744 kselftest/runner.sh $(INSTALL_PATH)/kselftest/
	install -m 744 kselftest/prefix.pl $(INSTALL_PATH)/kselftest/
	install -m 744 kselftest/ktap_helpers.sh $(INSTALL_PATH)/kselftest/
	install -m 744 kselftest/ksft.py $(INSTALL_PATH)/kselftest/
	install -m 744 run_kselftest.sh $(INSTALL_PATH)/
	: > $(TEST_LIST)
	@ret=1;	\
	for TARGET in $(TARGETS) $(INSTALL_DEP_TARGETS); do \
		BUILD_TARGET=$$BUILD/$$TARGET;	\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$TARGET install \
				INSTALL_PATH=$(INSTALL_PATH)/$$TARGET \
				SRC_PATH=$(shell readlink -e $$(pwd)) \
				OBJ_PATH=$(INSTALL_PATH) \
				O=$(abs_objtree);		\
		status=$$?;				\
		$(call ksft_record_build_status,install,$$TARGET); \
		$(if $(FORCE_TARGETS),[ $$status -eq 0 ] || exit $$status;) \
		[ $$status -eq 0 ] && ret=0;		\
	done; exit $$ret;


	@# Ask all targets to emit their test scripts
	@# While building kselftest-list.text skip also non-existent TARGET dirs:
	@# they could be the result of a build failure and should NOT be
	@# included in the generated runlist.
	for TARGET in $(TARGETS); do \
		BUILD_TARGET=$$BUILD/$$TARGET;	\
		[ ! -d $(INSTALL_PATH)/$$TARGET ] && printf "Skipping non-existent dir: $$TARGET\n" && continue; \
		printf "Emit Tests for $$TARGET\n"; \
		$(MAKE) -s --no-print-directory OUTPUT=$$BUILD_TARGET COLLECTION=$$TARGET \
			-C $$TARGET emit_tests >> $(TEST_LIST); \
		status=$$?; \
		$(call ksft_record_build_status,install,$$TARGET); \
		(exit $$status); \
	done;
	@VERSION=$$(git describe HEAD 2>/dev/null); \
	if [ -n "$$VERSION" ]; then \
		echo "$$VERSION" > $(INSTALL_PATH)/VERSION; \
		printf "Version saved to $(INSTALL_PATH)/VERSION\n"; \
	else \
		printf "Unable to get version from git describe\n"; \
	fi
	@echo "**Kselftest Installation is complete: $(INSTALL_PATH)**"
else
	$(error Error: set INSTALL_PATH to use install)
endif

FORMAT ?= .gz
TAR_PATH = $(abspath ${INSTALL_PATH}/kselftest-packages/kselftest.tar${FORMAT})
gen_tar: install
	@mkdir -p ${INSTALL_PATH}/kselftest-packages/
	@tar caf ${TAR_PATH} --exclude=kselftest-packages -C ${INSTALL_PATH} .
	@echo "Created ${TAR_PATH}"

clean:
	@for TARGET in $(TARGETS) $(INSTALL_DEP_TARGETS); do \
		BUILD_TARGET=$$BUILD/$$TARGET;	\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$TARGET clean;\
	done;

.PHONY: all run_tests hotplug run_hotplug clean_hotplug run_pstore_crash install clean gen_tar
