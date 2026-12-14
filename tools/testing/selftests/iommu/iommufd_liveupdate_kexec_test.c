// SPDX-License-Identifier: GPL-2.0-only

/*
 * Copyright (c) 2026, Google LLC.
 * Samiullah Khawaja <skhawaja@google.com>
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <stdbool.h>
#include <unistd.h>
#include <limits.h>

#define __EXPORTED_HEADERS__
#include <linux/falloc.h>
#include <linux/iommufd.h>
#include <linux/types.h>
#include <linux/vfio.h>
#include <linux/sizes.h>
#include <libliveupdate.h>

#include "../kselftest.h"
#include "../../../../drivers/iommu/iommufd/iommufd_test.h"

#define ksft_assert(condition) \
	do { \
		if (!(condition)) \
			fail_exit("Failed: %s", #condition); \
	} while (0)

static const char *device_cdev_path;
static const char state_session[] = "state-iommufd-cdev";
static const char iommufd_session[] = "iommufd-test-cdev";

static const uint64_t STATE_TOKEN;
static const uint64_t IOMMUFD_TOKEN = 0x123456;
static const uint64_t HWPT_TOKEN = 0x789012;
static const uint64_t MEMFD_TOKEN = 0x890123;

static int open_cdev(const char *vfio_cdev_path)
{
	int cdev_fd;

	cdev_fd = open(vfio_cdev_path, O_RDWR);
	if (cdev_fd < 0)
		ksft_exit_skip("Failed to open VFIO cdev: %s\n", vfio_cdev_path);

	return cdev_fd;
}

static int open_iommufd(void)
{
	int iommufd;

	iommufd = open("/dev/iommu", O_RDWR);
	if (iommufd < 0)
		ksft_exit_skip("Failed to open /dev/iommu. IOMMUFD support not enabled.\n");

	return iommufd;
}

static int create_memfd(size_t size)
{
	int fd, ret;

	fd = memfd_create("buffer", 0);
	if (fd < 0)
		fail_exit("memfd_create failed");

	ret = ftruncate(fd, size);
	if (ret)
		fail_exit("ftruncate failed");

	return fd;
}

#define test_ioctl(fd, cmd, arg) \
	do { \
		if (ioctl(fd, cmd, arg)) \
			fail_exit("ioctl(%s) failed", #cmd); \
	} while (0)

#define test_luo_session_preserve_fd(session, fd, token) \
	do { \
		if (luo_session_preserve_fd(session, fd, token)) \
			fail_exit("luo_session_preserve_fd(%s) failed", #token); \
	} while (0)

static uint32_t setup_iommufd(int iommufd, int memfd, int cdev_fd,
			      uint32_t *dev_id)
{
	struct vfio_device_bind_iommufd bind = {
		.argsz = sizeof(bind),
		.flags = 0,
		.iommufd = iommufd,
	};
	struct iommu_ioas_alloc alloc_data = {
		.size = sizeof(alloc_data),
		.flags = 0,
	};
	struct iommu_hwpt_alloc hwpt_alloc = {
		.size = sizeof(hwpt_alloc),
		.flags = 0,
	};
	struct vfio_device_attach_iommufd_pt attach_data = {
		.argsz = sizeof(attach_data),
		.flags = 0,
	};
	struct iommu_hwpt_liveupdate_mark_preserve mark_preserve = {
		.size = sizeof(mark_preserve),
		.hwpt_token = HWPT_TOKEN,
	};
	struct iommu_ioas_map_file map_file = {
		.size = sizeof(map_file),
		.length = SZ_1M,
		.flags = IOMMU_IOAS_MAP_WRITEABLE |
				IOMMU_IOAS_MAP_READABLE |
				IOMMU_IOAS_MAP_FIXED_IOVA,
		.iova = SZ_4G,
		.fd = memfd,
		.start = 0,
	};

	test_ioctl(cdev_fd, VFIO_DEVICE_BIND_IOMMUFD, &bind);

	test_ioctl(iommufd, IOMMU_IOAS_ALLOC, &alloc_data);

	hwpt_alloc.dev_id = bind.out_devid;
	hwpt_alloc.pt_id = alloc_data.out_ioas_id;
	test_ioctl(iommufd, IOMMU_HWPT_ALLOC, &hwpt_alloc);

	attach_data.pt_id = hwpt_alloc.out_hwpt_id;
	test_ioctl(cdev_fd, VFIO_DEVICE_ATTACH_IOMMUFD_PT, &attach_data);

	map_file.ioas_id = alloc_data.out_ioas_id;
	test_ioctl(iommufd, IOMMU_IOAS_MAP_FILE, &map_file);

	map_file.iova = SZ_4G + SZ_1M;
	map_file.start = SZ_1M;
	test_ioctl(iommufd, IOMMU_IOAS_MAP_FILE, &map_file);

	mark_preserve.hwpt_id = attach_data.pt_id;
	if (ioctl(iommufd, IOMMU_HWPT_LIVEUPDATE_MARK_PRESERVE, &mark_preserve)) {
		if (errno == ENOTTY)
			ksft_exit_skip("IOMMU live update support not enabled\n");
		fail_exit("IOMMU_HWPT_LIVEUPDATE_MARK_PRESERVE failed");
	}

	*dev_id = bind.out_devid;
	return alloc_data.out_ioas_id;
}

/* Preserve the IOMMU state of the device, using the iommufd selftest support. */
static int preserve_device(int iommufd, uint32_t dev_id)
{
	struct iommu_test_cmd cmd = {
		.size = sizeof(cmd),
		.op = IOMMU_TEST_OP_LIVEUPDATE_PRESERVE_DEV,
		.id = dev_id,
	};

	return ioctl(iommufd, IOMMU_TEST_CMD, &cmd);
}

static void before_kexec(int luo_fd)
{
	struct iommu_ioas_unmap unmap = {
		.size = sizeof(unmap),
		.iova = SZ_4G + SZ_1M,
		.length = SZ_1M,
	};
	int iommufd, cdev_fd, memfd, session;
	uint32_t ioas_id, dev_id;

	create_state_file(luo_fd, state_session, STATE_TOKEN, /*next_stage=*/2);

	session = luo_create_session(luo_fd, iommufd_session);
	if (session < 0)
		fail_exit("luo_create_session failed");

	iommufd = open_iommufd();
	memfd = create_memfd(SZ_2M);
	cdev_fd = open_cdev(device_cdev_path);

	ioas_id = setup_iommufd(iommufd, memfd, cdev_fd, &dev_id);

	/* Cannot preserve the device before its HWPT is preserved. */
	if (!preserve_device(iommufd, dev_id))
		fail_exit("Preserving device before iommufd should fail");
	if (errno == ENOTTY)
		ksft_exit_skip("IOMMUFD selftest support not enabled\n");

	/* Cannot preserve iommufd without preserving memfd. */
	if (!luo_session_preserve_fd(session, iommufd, IOMMUFD_TOKEN))
		fail_exit("Preserving iommufd without memfd should fail");

	if (fallocate(memfd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
		      SZ_1M, SZ_1M))
		fail_exit("fallocate punch hole failed");

	test_luo_session_preserve_fd(session, memfd, MEMFD_TOKEN);

	/* Cannot preserve iommufd when mapped memfd pages have a hole punched. */
	if (!luo_session_preserve_fd(session, iommufd, IOMMUFD_TOKEN))
		fail_exit("Preserving iommufd with hole-punched pages should fail");

	unmap.ioas_id = ioas_id;
	test_ioctl(iommufd, IOMMU_IOAS_UNMAP, &unmap);

	test_luo_session_preserve_fd(session, iommufd, IOMMUFD_TOKEN);

	if (preserve_device(iommufd, dev_id))
		fail_exit("Preserving device failed");

	if (!preserve_device(iommufd, dev_id) || errno != EBUSY)
		fail_exit("Preserving device twice should fail with EBUSY");

	/* Closing the session unpreserves the device and the iommufd. */
	close(session);
	session = luo_create_session(luo_fd, iommufd_session);
	if (session < 0)
		fail_exit("luo_create_session failed");

	test_luo_session_preserve_fd(session, memfd, MEMFD_TOKEN);
	test_luo_session_preserve_fd(session, iommufd, IOMMUFD_TOKEN);

	if (preserve_device(iommufd, dev_id))
		fail_exit("Preserving device failed");

	close(luo_fd);
	daemonize_and_wait();
}

static void after_kexec(int luo_fd, int state_session_fd)
{
	struct vfio_device_bind_iommufd bind = {
		.argsz = sizeof(bind),
		.flags = 0,
	};
	int iommufd, cdev_fd, session, stage;

	restore_and_read_stage(state_session_fd, STATE_TOKEN, &stage);
	ksft_assert(stage == 2);

	/* The restored device is owned until its iommufd is restored. */
	cdev_fd = open(device_cdev_path, O_RDWR);
	if (cdev_fd < 0)
		fail_exit("Failed to open VFIO cdev: %s", device_cdev_path);

	bind.iommufd = open("/dev/iommu", O_RDWR);
	if (bind.iommufd < 0)
		fail_exit("Failed to open /dev/iommu");

	if (!ioctl(cdev_fd, VFIO_DEVICE_BIND_IOMMUFD, &bind) || errno != EPERM)
		fail_exit("Binding the restored device should fail with EPERM");

	session = luo_retrieve_session(luo_fd, iommufd_session);
	if (session < 0)
		fail_exit("luo_retrieve_session failed");

	iommufd = luo_session_retrieve_fd(session, IOMMUFD_TOKEN);
	if (iommufd >= 0)
		fail_exit("iommufd should not be retrievable yet");

	/* Should fail */
	if (luo_session_finish(session) == 0)
		fail_exit("luo_session_finish should fail if iommufd is not restored");

	if (luo_session_finish(state_session_fd) < 0)
		fail_exit("luo_session_finish for state session");
	close(state_session_fd);

	ksft_print_msg("[STAGE 2] Test passed\n");
}

int main(int argc, char *argv[])
{
	/* Skip the stage option, luo_test() parses it again. */
	while (getopt(argc, argv, "s:") != -1)
		;

	if (optind >= argc)
		ksft_exit_fail_msg("Usage: %s [-s <stage>] <vfio_cdev_path>\n",
				   argv[0]);

	device_cdev_path = argv[optind];

	return luo_test(argc, argv, state_session, before_kexec, after_kexec);
}
