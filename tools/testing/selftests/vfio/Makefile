ARCH ?= $(shell uname -m)

VFIO_ARCH_SUPPORTED := $(filter $(ARCH),aarch64 arm64 x86 x86_64)

# The top-level selftests Makefile normalizes ppc64/ppc64le to ARCH=powerpc,
# which also covers 32-bit PowerPC. Only build for 64-bit targets, so ask the
# compiler that lib.mk is going to select what it targets. lib.mk has not been
# included yet, so mirror its logic: it assigns CC unconditionally, which only
# a command line CC (or an override) can beat, and otherwise uses clang with
# the target of CROSS_COMPILE or ARCH for LLVM=, and $(CROSS_COMPILE)gcc if not.
# lib.mk appends --target= to CLANG_FLAGS, so the generated target comes last.
# The flags are those of the compile rules below: a command line CFLAGS
# replaces the CFLAGS assignments of this Makefile and lib.mk.
ifneq (,$(filter $(ARCH),powerpc ppc64 ppc64le))
ifneq (,$(filter command% %override,$(origin CC)))
VFIO_PPC_CC := $(CC)
else ifneq ($(LLVM),)
ifeq ($(CROSS_COMPILE)$(filter powerpc,$(ARCH)),)
$(error Specify CROSS_COMPILE or ARCH=powerpc to select the clang target)
endif
VFIO_PPC_CC := $(if $(filter %/,$(LLVM)),$(LLVM))clang$(if $(filter -%,$(LLVM)),$(LLVM)) \
	       $(CLANG_FLAGS) \
	       $(if $(CROSS_COMPILE),--target=$(notdir $(CROSS_COMPILE:%-=%)),--target=powerpc64le-linux-gnu)
else
VFIO_PPC_CC := $(CROSS_COMPILE)gcc
endif
ifneq (,$(filter command% %override,$(origin CFLAGS)))
VFIO_PPC_CFLAGS := $(CFLAGS)
else
VFIO_PPC_CFLAGS := $(USERCFLAGS) $(EXTRA_CFLAGS)
endif
VFIO_PPC_PROBE := $(shell echo __powerpc64__ | $(VFIO_PPC_CC) $(VFIO_PPC_CFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -x c -E -P - 2>/dev/null && echo ok)
# A compiler that cannot be run is an error, not a 32-bit target.
ifeq (,$(filter ok,$(VFIO_PPC_PROBE)))
$(error Cannot run '$(VFIO_PPC_CC)' to detect the PowerPC word size)
endif
ifneq (,$(filter 1,$(VFIO_PPC_PROBE)))
VFIO_ARCH_SUPPORTED := $(ARCH)
endif
endif

ifeq (,$(VFIO_ARCH_SUPPORTED))
# Do nothing on unsupported architectures
include ../lib.mk
else

CFLAGS = $(KHDR_INCLUDES)
TEST_GEN_PROGS += vfio_dma_mapping_test
TEST_GEN_PROGS += vfio_dma_mapping_mmio_test
TEST_GEN_PROGS += vfio_iommufd_setup_test
TEST_GEN_PROGS += vfio_iova_allocator_test
TEST_GEN_PROGS += vfio_pci_device_test
TEST_GEN_PROGS += vfio_pci_device_init_perf_test
TEST_GEN_PROGS += vfio_pci_driver_test
TEST_GEN_PROGS += vfio_pci_sriov_uapi_test
TEST_GEN_PROGS += vfio_spapr_ddw_test

TEST_FILES += scripts/cleanup.sh
TEST_FILES += scripts/lib.sh
TEST_FILES += scripts/run.sh
TEST_FILES += scripts/setup.sh

include ../lib.mk
include lib/libvfio.mk

CFLAGS += -I$(top_srcdir)/tools/include
CFLAGS += -MD
CFLAGS += -Wall -Werror
CFLAGS += $(EXTRA_CFLAGS)

LDFLAGS += -pthread

$(TEST_GEN_PROGS): $(OUTPUT)/%: $(OUTPUT)/%.o $(LIBVFIO_O)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) $< $(LIBVFIO_O) $(LDLIBS) -o $@

TEST_GEN_PROGS_O = $(patsubst %, %.o, $(TEST_GEN_PROGS))
$(TEST_GEN_PROGS_O): $(OUTPUT)/%.o: %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -c $< -o $@

TEST_DEP_FILES = $(patsubst %.o, %.d, $(TEST_GEN_PROGS_O) $(LIBVFIO_O))
-include $(TEST_DEP_FILES)

EXTRA_CLEAN += $(TEST_GEN_PROGS_O) $(TEST_DEP_FILES)

endif
