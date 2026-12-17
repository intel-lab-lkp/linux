// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 Opinsys Oy */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <linux/loop.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "dm-crypt.h"

#define VOLUME_SECTORS 2048
#define SECTOR_SIZE 512

enum sector_op {
	WRITE_SECTOR,
	CHECK_CIPHERTEXT,
	READ_SECTOR,
};

struct volume {
	char name[sizeof("trusted-keys-") + 2 * sizeof(unsigned long)];
	unsigned char sector[SECTOR_SIZE];
	dev_t loop;
	int dm;
};

static int close_fd(int fd, struct key_error *error, int rc, const char *operation)
{
	return close(fd) ? key_cleanup(error, rc, operation, -errno) : rc;
}

static int open_control(const char *path, struct key_error *error)
{
	int fd;

	error->operation = path;
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		error->unavailable = errno == ENOENT || errno == ENODEV ||
				     errno == EACCES || errno == EPERM;
		return -errno;
	}
	return fd;
}

static int open_loop(int control, int backing, struct key_error *error)
{
	struct loop_config config = {
		.fd = backing,
		.info.lo_flags = LO_FLAGS_AUTOCLEAR,
	};
	int fd, n, rc, i;
	char path[32];

	error->operation = "configure loop device";
	for (i = 0; i < 64; i++) {
		n = ioctl(control, LOOP_CTL_GET_FREE);
		if (n < 0)
			return -errno;
		snprintf(path, sizeof(path), "/dev/loop%d", n);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			return -errno;
		if (!ioctl(fd, LOOP_CONFIGURE, &config))
			return fd;
		rc = close_fd(fd, error, -errno, "close loop device");
		if (rc != -EBUSY || error->cleanup_error)
			return rc;
	}
	return -EBUSY;
}

static int dm_ioctl(int fd, unsigned long cmd, const char *name, dev_t *dev)
{
	struct dm_ioctl dm = {
		.version = { DM_VERSION_MAJOR },
		.data_size = sizeof(dm),
		.data_start = sizeof(dm),
	};
	int retries = 100;

	snprintf(dm.name, sizeof(dm.name), "%s", name);
	while (ioctl(fd, cmd, &dm)) {
		if (cmd != DM_DEV_REMOVE || errno != EBUSY || !retries)
			return -errno;
		/* Let udev finish probing before falling back to last-close removal. */
		usleep(10000);
		if (!--retries)
			dm.flags = DM_DEFERRED_REMOVE;
	}
	if (cmd == DM_DEV_REMOVE && (dm.flags & DM_DEFERRED_REMOVE))
		return -EBUSY;
	if (dev)
		*dev = dm.dev;
	return 0;
}

static int dm_load_crypt(const struct volume *vol)
{
	struct {
		struct dm_ioctl dm;
		struct dm_target_spec spec;
		char params[128];
	} table = {
		.dm = {
			.version = { DM_VERSION_MAJOR },
			.data_size = sizeof(table),
			.data_start = sizeof(struct dm_ioctl),
			.target_count = 1,
		},
		.spec = {
			.length = VOLUME_SECTORS,
			.target_type = "crypt",
		},
	};

	snprintf(table.dm.name, sizeof(table.dm.name), "%s", vol->name);
	snprintf(table.params, sizeof(table.params),
		 "aes-xts-plain64 :64:trusted:%s 0 %u:%u 0", vol->name,
		 major(vol->loop), minor(vol->loop));
	return ioctl(vol->dm, DM_TABLE_LOAD, &table) ? -errno : 0;
}

static int sector_io(int fd, const unsigned char *sector, enum sector_op op,
		     struct key_error *error)
{
	unsigned char readback[SECTOR_SIZE];
	ssize_t n;

	if (op == WRITE_SECTOR) {
		error->operation = "write encrypted sector";
		n = pwrite(fd, sector, SECTOR_SIZE, 0);
		if (n != SECTOR_SIZE)
			return n < 0 ? -errno : -EIO;
		error->operation = "flush encrypted sector";
		return fsync(fd) ? -errno : 0;
	}

	error->operation = op == CHECK_CIPHERTEXT ? "read backing sector" :
						    "read decrypted sector";
	n = pread(fd, readback, sizeof(readback), 0);
	if (n != SECTOR_SIZE)
		return n < 0 ? -errno : -EIO;
	if (op == CHECK_CIPHERTEXT) {
		error->operation = "check backing sector for plaintext";
		return memcmp(sector, readback, sizeof(readback)) ? 0 : -EBADMSG;
	}
	error->operation = "compare decrypted sector";
	return memcmp(sector, readback, sizeof(readback)) ? -EBADMSG : 0;
}

static int activate_volume(const struct volume *vol,
			   const struct pcr_policy *policy, char *load,
			   dev_t *dev, struct key_error *error)
{
	int key, rc;

	if (policy) {
		key = seal_key(vol->name, policy->seal, error);
	} else {
		error->operation = "reload volume key";
		key = add_key("trusted", vol->name, load);
	}
	if (key < 0)
		return key;

	error->operation = "load dm-crypt table";
	rc = dm_load_crypt(vol);
	/* The first table load also requests the xts(aes) transform. */
	if (policy && rc == -ENOENT) {
		error->operation = "xts(aes) required";
		error->unavailable = true;
	}
	if (!rc) {
		error->operation = "activate dm-crypt mapping";
		rc = dm_ioctl(vol->dm, DM_DEV_SUSPEND, vol->name, dev);
	}
	if (!rc && policy)
		rc = policy_payload(key, policy, NULL, NULL, load,
				    POLICY_LOAD_SIZE, error);
	return key_cleanup(error, rc, "unlink volume key", unlink_key(key));
}

static int volume_io(const struct volume *vol, const struct pcr_policy *policy,
		     char *load, struct key_error *error)
{
	int fd, rc, ret;
	struct stat st;
	char path[32];
	dev_t dev;

	error->operation = "create dm-crypt mapping";
	rc = dm_ioctl(vol->dm, DM_DEV_CREATE, vol->name, NULL);
	if (rc)
		return rc;
	rc = activate_volume(vol, policy, load, &dev, error);
	if (rc)
		goto remove;

	error->operation = "open dm-crypt device";
	snprintf(path, sizeof(path), "/dev/dm-%u", minor(dev));
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		rc = -errno;
		goto remove;
	}
	error->operation = "verify dm-crypt device";
	if (fstat(fd, &st))
		rc = -errno;
	else if (!S_ISBLK(st.st_mode) || st.st_rdev != dev)
		rc = -ENODEV;
	else
		rc = sector_io(fd, vol->sector, policy ? WRITE_SECTOR : READ_SECTOR, error);
	rc = close_fd(fd, error, rc, "close dm-crypt device");
remove:
	ret = dm_ioctl(vol->dm, DM_DEV_REMOVE, vol->name, NULL);
	return key_cleanup(error, rc, "remove dm-crypt mapping", ret);
}

int crypt_roundtrip(const struct pcr_policy *policy, struct key_error *error)
{
	int control, backing, loop, rc;
	char load[POLICY_LOAD_SIZE];
	unsigned long token;
	struct volume vol;
	struct stat st;
	ssize_t n;

	*error = (struct key_error){ .operation = "generate test sector" };
	n = getrandom(vol.sector, sizeof(vol.sector), 0);
	if (n != SECTOR_SIZE)
		return n < 0 ? -errno : -EIO;
	memcpy(&token, vol.sector, sizeof(token));
	snprintf(vol.name, sizeof(vol.name), "trusted-keys-%lx", token);
	vol.dm = open_control("/dev/mapper/control", error);
	if (vol.dm < 0)
		return vol.dm;
	error->operation = "probe dm-crypt target";
	rc = dm_ioctl(vol.dm, DM_GET_TARGET_VERSION, "crypt", NULL);
	if (rc) {
		error->unavailable = rc == -EINVAL;
		goto close_dm;
	}
	control = open_control("/dev/loop-control", error);
	if (control < 0) {
		rc = control;
		goto close_dm;
	}
	error->operation = "create backing file";
	backing = memfd_create(vol.name, MFD_CLOEXEC);
	if (backing < 0) {
		rc = -errno;
		goto close_control;
	}
	if (ftruncate(backing, VOLUME_SECTORS * SECTOR_SIZE)) {
		rc = -errno;
		goto close_backing;
	}
	loop = open_loop(control, backing, error);
	if (loop < 0) {
		rc = loop;
		goto close_backing;
	}
	error->operation = "identify loop device";
	if (fstat(loop, &st)) {
		rc = -errno;
		goto close_loop;
	}
	vol.loop = st.st_rdev;
	rc = volume_io(&vol, policy, load, error);
	if (!rc)
		rc = sector_io(backing, vol.sector, CHECK_CIPHERTEXT, error);
	if (!rc)
		rc = volume_io(&vol, NULL, load, error);
close_loop:
	rc = close_fd(loop, error, rc, "close loop device");
close_backing:
	rc = close_fd(backing, error, rc, "close backing file");
close_control:
	rc = close_fd(control, error, rc, "close loop control");
close_dm:
	return close_fd(vol.dm, error, rc, "close mapper control");
}
