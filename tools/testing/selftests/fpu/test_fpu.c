// SPDX-License-Identifier: GPL-2.0+
/* This testcase operates with the test_fpu kernel driver.
 * It modifies the FPU control register in user mode and calls the kernel
 * module to perform floating point operations in the kernel. The control
 * register value should be independent between kernel and user mode.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <err.h>
#include <errno.h>
#include <fenv.h>
#include <unistd.h>
#include <fcntl.h>

#include "../kselftest.h"

/* Reading again on the same fd just consumes the rest of "1\n". */
static void run_test(const char *mode, bool first)
{
	const char *path = "/sys/kernel/debug/selftest_helpers/test_fpu";
	int fd = open(path, O_RDONLY);
	ssize_t n;
	char val;

	if (fd < 0) {
		if (first && (errno == ENOENT || errno == EACCES || errno == EPERM))
			err(KSFT_SKIP, "[SKIP] %s", path);
		err(KSFT_FAIL, "[FAIL] %s", path);
	}

	n = read(fd, &val, 1);
	if (n < 0)
		err(KSFT_FAIL, "[FAIL] read with %s", mode);
	close(fd);
	if (n != 1 || val != '1')
		errx(KSFT_FAIL, "[FAIL] expected '1' with %s", mode);
}

int main(void)
{
	run_test("default rounding mode", true);

	fesetround(FE_DOWNWARD);
	run_test("downward rounding mode", false);
	if (fegetround() != FE_DOWNWARD)
		errx(KSFT_FAIL, "[FAIL] usermode rounding mode clobbered");

	/* Note: the tests up to this point are quite safe and will only return
	 * an error. But the exception mask setting can cause misbehaving kernel
	 * to crash.
	 */
	feclearexcept(FE_ALL_EXCEPT);
	feenableexcept(FE_ALL_EXCEPT);
	run_test("FPU exceptions unmasked", false);
	if (fegetexcept() != FE_ALL_EXCEPT)
		errx(KSFT_FAIL, "[FAIL] usermode fpu exception mask clobbered");

	printf("[OK]\ttest_fpu\n");
	return KSFT_PASS;
}
