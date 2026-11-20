// SPDX-License-Identifier: (GPL-2.0 OR BSD-3-Clause)
/*
 * An io_uring read chooses its own file offset. The TPM character devices
 * must ignore it and return the response from its start.
 */

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <io_uring/mini_liburing.h>
#include "../kselftest.h"

#define RING_ENTRIES	4
#define BUF_LEN		4096
#define POLL_TIMEOUT_MS	10000
#define TPM_VERSION_FILE	"/sys/class/tpm/tpm0/tpm_version_major"
struct tpm_header {
	uint16_t tag;
	uint32_t size;
	uint32_t return_code;
} __attribute__((packed));

/* TPM2_GetCapability(TPM_CAP_TPM_PROPERTIES, TPM_PT_FIXED, 1) */
static const unsigned char cmd[] = {
	0x80, 0x01,		/* TPM_ST_NO_SESSIONS */
	0x00, 0x00, 0x00, 0x16,	/* command size */
	0x00, 0x00, 0x01, 0x7a,	/* TPM_CC_GetCapability */
	0x00, 0x00, 0x00, 0x06,	/* TPM_CAP_TPM_PROPERTIES */
	0x00, 0x00, 0x01, 0x00,	/* TPM_PT_FIXED */
	0x00, 0x00, 0x00, 0x01,	/* property count */
};

static void test_read(struct io_uring *ring, const char *path)
{
	static char buf[BUF_LEN];
	const struct tpm_header *hdr = (const void *)buf;
	struct pollfd pfd = { .events = POLLIN };
	struct io_uring_sqe *sqe;
	struct io_uring_cqe *cqe;
	int fd, ret, res;

	fd = open(path, O_RDWR);
	if (fd < 0) {
		if (errno == ENOENT)
			ksft_test_result_skip("%s: not present\n", path);
		else
			ksft_test_result_fail("%s: open: %s\n", path,
					      strerror(errno));
		return;
	}

	if (write(fd, cmd, sizeof(cmd)) != sizeof(cmd)) {
		ksft_test_result_fail("%s: write: %s\n", path, strerror(errno));
		goto out;
	}

	pfd.fd = fd;
	if (poll(&pfd, 1, POLL_TIMEOUT_MS) != 1) {
		ksft_test_result_fail("%s: no response to the command\n", path);
		goto out;
	}

	sqe = io_uring_get_sqe(ring);
	memset(sqe, 0, sizeof(*sqe));
	sqe->opcode = IORING_OP_READ;
	sqe->fd = fd;
	/*
	 * Inside the response buffer: an unpatched kernel returns the response
	 * without its header instead of reading out of bounds
	 */
	sqe->off = sizeof(*hdr);
	sqe->addr = (unsigned long)buf;
	sqe->len = BUF_LEN;
	ret = io_uring_submit(ring);
	if (ret != 1) {
		ksft_test_result_fail("%s: io_uring_submit: %d\n", path, ret);
		goto out;
	}
	ret = io_uring_wait_cqe(ring, &cqe);
	if (ret) {
		ksft_test_result_fail("%s: io_uring_wait_cqe: %d\n", path, ret);
		goto out;
	}
	res = cqe->res;
	io_uring_cqe_seen(ring);

	/* the offset is ignored: the whole response, from its start */
	ksft_test_result(res >= (int)sizeof(*hdr) &&
			 be32toh(hdr->size) == res && !hdr->return_code,
			 "%s: io_uring read %d\n", path, res);
out:
	close(fd);
}

/* the command is TPM2 only; test_smoke.sh skips the same way */
static int tpm_version_major(void)
{
	FILE *f = fopen(TPM_VERSION_FILE, "r");
	int major = 0;

	if (f) {
		if (fscanf(f, "%d", &major) != 1)
			major = 0;
		fclose(f);
	}
	return major;
}

int main(void)
{
	struct io_uring ring;

	ksft_print_header();
	if (tpm_version_major() != 2)
		ksft_exit_skip("no TPM 2.0 device\n");
	if (io_uring_queue_init(RING_ENTRIES, &ring, 0)) {
		/* not built in, or disabled by kernel.io_uring_disabled */
		if (errno == ENOSYS || errno == EPERM)
			ksft_exit_skip("io_uring_setup: %s\n", strerror(errno));
		ksft_exit_fail_msg("io_uring_queue_init: %s\n", strerror(errno));
	}
	ksft_set_plan(2);

	test_read(&ring, "/dev/tpm0");
	test_read(&ring, "/dev/tpmrm0");

	io_uring_queue_exit(&ring);
	ksft_finished();
}
