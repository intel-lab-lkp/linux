// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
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
	self->iommu = iommu_init(default_iommu_mode);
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

static int clear_soft_dirty_refs(void)
{
	ssize_t ret;
	int fd;

	fd = open("/proc/self/clear_refs", O_WRONLY);
	if (fd < 0)
		return -errno;

	ret = write(fd, "4\n", 2);
	if (ret < 0)
		ret = -errno;
	else
		VFIO_ASSERT_EQ(ret, 2);

	VFIO_ASSERT_EQ(close(fd), 0);
	return ret < 0 ? ret : 0;
}

TEST_F(vfio_pci_device_test, bar_write_fault_after_clear_refs)
{
	const u32 rw_mmap_flags = VFIO_REGION_INFO_FLAG_MMAP |
				  VFIO_REGION_INFO_FLAG_READ |
				  VFIO_REGION_INFO_FLAG_WRITE;
	struct vfio_pci_bar *bar;
	bool tested = false;
	int ret, i;
	u32 val;

	ret = clear_soft_dirty_refs();
	if (ret == -ENOENT || ret == -EINVAL)
		SKIP(return, "soft-dirty clear_refs unsupported (%d)\n", ret);
	ASSERT_EQ(0, ret);

	vfio_pci_cmd_set(self->device, PCI_COMMAND_MEMORY);

	for (i = 0; i < PCI_STD_NUM_BARS; i++) {
		void *vaddr;

		bar = &self->device->bars[i];
		if ((bar->info.flags & rw_mmap_flags) != rw_mmap_flags)
			continue;

		ASSERT_NE(NULL, bar->vaddr);

		/*
		 * clear_soft_dirty_refs() stripped write permissions from
		 * vma->vm_page_prot on the unpopulated BAR mapping created by
		 * vfio_pci_device_init(). Fault it read-only first, then write
		 * to exercise in-place write-upgrade (wp_huge_pmd/wp_huge_pud).
		 */
		val = READ_ONCE(*(u32 *)bar->vaddr);
		WRITE_ONCE(*(u32 *)bar->vaddr, val);

		/*
		 * Replace the VMA with a fresh unpopulated mapping at the same
		 * hugepage-aligned address, clear soft-dirty again, and fault
		 * with an immediate store to exercise initial write insertion
		 * (vmf_insert_pfn_pmd/pud with write=true).
		 */
		vaddr = mmap(bar->vaddr, bar->info.size, PROT_READ | PROT_WRITE,
			     MAP_SHARED | MAP_FIXED, self->device->fd,
			     bar->info.offset);
		ASSERT_EQ(bar->vaddr, vaddr);
		madvise(bar->vaddr, bar->info.size, MADV_HUGEPAGE);

		ASSERT_EQ(0, clear_soft_dirty_refs());

		WRITE_ONCE(*(u32 *)bar->vaddr, val);
		(void)READ_ONCE(*(u32 *)bar->vaddr);

		tested = true;
	}

	vfio_pci_cmd_clear(self->device, PCI_COMMAND_MEMORY);

	if (!tested)
		SKIP(return, "No mappable read/write BAR on %s\n", device_bdf);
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
	self->iommu = iommu_init(default_iommu_mode);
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
