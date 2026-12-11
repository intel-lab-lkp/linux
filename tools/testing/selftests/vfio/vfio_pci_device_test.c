// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/ioctl.h>
#include <sys/mman.h>

#include <linux/compiler.h>
#include <linux/limits.h>
#include <linux/pci_regs.h>
#include <linux/sizes.h>
#include <linux/vfio.h>

#include <libvfio.h>

#include "kselftest_harness.h"

static const char *device_bdf;

/*
 * Limit the number of MSIs enabled/disabled by the test regardless of the
 * number of MSIs the device itself supports, e.g. to avoid hitting IRTE limits.
 */
#define MAX_TEST_MSI 16U

FIXTURE(vfio_pci_device_test) {
	struct iommu *iommu;
	struct vfio_pci_device *device;
};

FIXTURE_SETUP(vfio_pci_device_test)
{
	SKIP_IF_IOMMU_MODE_UNAVAILABLE(return, NULL);

	self->iommu = iommu_init(NULL);
	self->device = vfio_pci_device_init(device_bdf, self->iommu);
}

FIXTURE_TEARDOWN(vfio_pci_device_test)
{
	vfio_pci_device_cleanup(self->device);
	iommu_cleanup(self->iommu);
}

#define read_pci_id_from_sysfs(_file) ({					\
	char __sysfs_path[PATH_MAX];						\
	char __buf[32];								\
	int __fd;								\
										\
	snprintf_assert(__sysfs_path, PATH_MAX, "/sys/bus/pci/devices/%s/%s",	\
			device_bdf, _file);					\
	ASSERT_GT((__fd = open(__sysfs_path, O_RDONLY)), 0);			\
	ASSERT_GT(read(__fd, __buf, ARRAY_SIZE(__buf)), 0);			\
	ASSERT_EQ(0, close(__fd));						\
	(u16)strtoul(__buf, NULL, 0);						\
})

TEST_F(vfio_pci_device_test, config_space_read_write)
{
	u16 vendor, device;
	u16 command;

	/* Check that Vendor and Device match what the kernel reports. */
	vendor = read_pci_id_from_sysfs("vendor");
	device = read_pci_id_from_sysfs("device");
	ASSERT_TRUE(vfio_pci_device_match(self->device, vendor, device));

	printf("Vendor: %04x, Device: %04x\n", vendor, device);

	command = vfio_pci_config_readw(self->device, PCI_COMMAND);
	ASSERT_FALSE(command & PCI_COMMAND_MASTER);

	vfio_pci_config_writew(self->device, PCI_COMMAND, command | PCI_COMMAND_MASTER);
	command = vfio_pci_config_readw(self->device, PCI_COMMAND);
	ASSERT_TRUE(command & PCI_COMMAND_MASTER);
	printf("Enabled Bus Mastering (command: %04x)\n", command);

	vfio_pci_config_writew(self->device, PCI_COMMAND, command & ~PCI_COMMAND_MASTER);
	command = vfio_pci_config_readw(self->device, PCI_COMMAND);
	ASSERT_FALSE(command & PCI_COMMAND_MASTER);
	printf("Disabled Bus Mastering (command: %04x)\n", command);
}

TEST_F(vfio_pci_device_test, validate_bars)
{
	struct vfio_pci_bar *bar;
	int i;

	for (i = 0; i < PCI_STD_NUM_BARS; i++) {
		bar = &self->device->bars[i];

		if (!(bar->info.flags & VFIO_REGION_INFO_FLAG_MMAP)) {
			printf("BAR %d does not support mmap()\n", i);
			ASSERT_EQ(NULL, bar->vaddr);
			continue;
		}

		/*
		 * BARs that support mmap() should be automatically mapped by
		 * vfio_pci_device_init().
		 */
		ASSERT_NE(NULL, bar->vaddr);
		ASSERT_NE(0, bar->info.size);
		printf("BAR %d mapped at %p (size 0x%llx)\n", i, bar->vaddr, bar->info.size);
	}
}

struct vma_smaps_info {
	bool thp_eligible;
	bool soft_dirty;
};

static int read_hpage_pmd_size(u64 *size)
{
	unsigned long long val;
	FILE *f;
	int ret;

	f = fopen("/sys/kernel/mm/transparent_hugepage/hpage_pmd_size", "r");
	if (!f)
		return -errno;

	ret = fscanf(f, "%llu", &val) == 1 ? 0 : -EINVAL;
	VFIO_ASSERT_EQ(fclose(f), 0);
	if (!ret)
		*size = val;
	return ret;
}

static int read_vma_smaps_info(void *vaddr, struct vma_smaps_info *info)
{
	unsigned long addr = (unsigned long)vaddr;
	unsigned long start, end;
	bool in_vma = false;
	char *line = NULL;
	int ret = -EINVAL;
	size_t len = 0;
	FILE *f;

	memset(info, 0, sizeof(*info));

	f = fopen("/proc/self/smaps", "r");
	if (!f)
		return -errno;

	while (getline(&line, &len, f) != -1) {
		unsigned int eligible;
		char perms[5];

		if (sscanf(line, "%lx-%lx %4s ", &start, &end, perms) == 3) {
			if (in_vma)
				break;
			in_vma = addr >= start && addr < end;
			continue;
		}
		if (!in_vma)
			continue;

		if (sscanf(line, "THPeligible: %u", &eligible) == 1) {
			info->thp_eligible = !!eligible;
			continue;
		}
		if (!strncmp(line, "VmFlags:", 8)) {
			char *tok, *saveptr;

			for (tok = strtok_r(line + 8, " \t\n", &saveptr); tok;
			     tok = strtok_r(NULL, " \t\n", &saveptr)) {
				if (!strcmp(tok, "sd")) {
					info->soft_dirty = true;
					break;
				}
			}
			ret = 0;
			break;
		}
	}

	free(line);
	VFIO_ASSERT_EQ(fclose(f), 0);
	return ret;
}

static void zap_bar_mappings(struct vfio_pci_device *device)
{
	vfio_pci_cmd_clear(device, PCI_COMMAND_MEMORY);
	vfio_pci_cmd_set(device, PCI_COMMAND_MEMORY);
}

static void clear_soft_dirty_refs(void)
{
	int fd;

	fd = open("/proc/self/clear_refs", O_WRONLY);
	VFIO_ASSERT_GE(fd, 0);
	VFIO_ASSERT_EQ(write(fd, "4\n", 2), 2);
	VFIO_ASSERT_EQ(close(fd), 0);
}

TEST_F(vfio_pci_device_test, bar_write_fault_after_clear_refs)
{
	struct vfio_pci_mem_bar mem_bar;
	struct vma_smaps_info smaps;
	u64 pmd_size;
	u32 *ptr;
	u32 orig;
	int ret;

	ret = read_hpage_pmd_size(&pmd_size);
	if (ret == -ENOENT)
		SKIP(return, "Transparent huge pages unsupported\n");
	ASSERT_EQ(0, ret);

	if (!vfio_pci_find_mem_bar(self->device, pmd_size, &mem_bar))
		SKIP(return, "No memory-backed BAR >= 0x%llx on %s\n",
		     (unsigned long long)pmd_size, device_bdf);

	ret = read_vma_smaps_info(mem_bar.vaddr, &smaps);
	if (ret == -ENOENT)
		SKIP(return, "/proc/self/smaps unsupported\n");
	ASSERT_EQ(0, ret);

	if (!smaps.thp_eligible)
		SKIP(return, "BAR mapping not eligible for huge faults\n");
	if (!smaps.soft_dirty)
		SKIP(return, "soft-dirty tracking unsupported\n");

	zap_bar_mappings(self->device);

	clear_soft_dirty_refs();
	ASSERT_EQ(0, read_vma_smaps_info(mem_bar.vaddr, &smaps));
	ASSERT_FALSE(smaps.soft_dirty);

	/*
	 * clear_soft_dirty_refs() stripped write permissions from
	 * vma->vm_page_prot on the unpopulated BAR mapping. Fault it read-only
	 * first, then write to exercise in-place write-upgrade
	 * (wp_huge_pmd/wp_huge_pud).
	 */
	ptr = mem_bar.vaddr;
	orig = READ_ONCE(*ptr);
	WRITE_ONCE(*ptr, ~orig);
	ASSERT_EQ(~orig, READ_ONCE(*ptr));

	/*
	 * Zap the BAR PTEs/PMDs (VM_SOFTDIRTY remains clear on the BAR VMA)
	 * and fault with an immediate store to exercise initial write
	 * insertion (vmf_insert_pfn_pmd/pud with write=true).
	 */
	zap_bar_mappings(self->device);

	WRITE_ONCE(*ptr, orig);
	ASSERT_EQ(orig, READ_ONCE(*ptr));
}

FIXTURE(vfio_pci_irq_test) {
	struct iommu *iommu;
	struct vfio_pci_device *device;
};

FIXTURE_VARIANT(vfio_pci_irq_test) {
	int irq_index;
};

FIXTURE_VARIANT_ADD(vfio_pci_irq_test, msi) {
	.irq_index = VFIO_PCI_MSI_IRQ_INDEX,
};

FIXTURE_VARIANT_ADD(vfio_pci_irq_test, msix) {
	.irq_index = VFIO_PCI_MSIX_IRQ_INDEX,
};

FIXTURE_SETUP(vfio_pci_irq_test)
{
	SKIP_IF_IOMMU_MODE_UNAVAILABLE(return, NULL);

	self->iommu = iommu_init(NULL);
	self->device = vfio_pci_device_init(device_bdf, self->iommu);
}

FIXTURE_TEARDOWN(vfio_pci_irq_test)
{
	vfio_pci_device_cleanup(self->device);
	iommu_cleanup(self->iommu);
}

TEST_F(vfio_pci_irq_test, enable_trigger_disable)
{
	bool msix = variant->irq_index == VFIO_PCI_MSIX_IRQ_INDEX;
	int msi_eventfd;
	u32 count;
	u64 value;
	int i;

	if (msix)
		count = self->device->msix_info.count;
	else
		count = self->device->msi_info.count;

	count = min(count, MAX_TEST_MSI);

	if (!count)
		SKIP(return, "MSI%s: not supported\n", msix ? "-x" : "");

	vfio_pci_irq_enable(self->device, variant->irq_index, 0, count);
	printf("MSI%s: enabled %d interrupts\n", msix ? "-x" : "", count);

	for (i = 0; i < count; i++) {
		msi_eventfd = self->device->msi_eventfds[i];

		fcntl_set_nonblock(msi_eventfd);
		ASSERT_EQ(-1, read(msi_eventfd, &value, 8));
		ASSERT_EQ(EAGAIN, errno);

		vfio_pci_irq_trigger(self->device, variant->irq_index, i);

		ASSERT_EQ(8, read(msi_eventfd, &value, 8));
		ASSERT_EQ(1, value);
	}

	vfio_pci_irq_disable(self->device, variant->irq_index);
}

TEST_F(vfio_pci_device_test, reset)
{
	if (!(self->device->info.flags & VFIO_DEVICE_FLAGS_RESET))
		SKIP(return, "Device does not support reset\n");

	vfio_pci_device_reset(self->device);
}

int main(int argc, char *argv[])
{
	device_bdf = vfio_selftests_get_bdf(&argc, argv);
	return test_harness_run(argc, argv);
}
