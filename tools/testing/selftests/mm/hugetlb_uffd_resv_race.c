// SPDX-License-Identifier: GPL-2.0
/*
 * Reproducer for: mm/hugetlb: race with hugetlb_reserve_pages() drops
 * reservation.
 *
 * Thread A: UFFDIO_COPY into a MAP_SHARED | MAP_NORESERVE hugetlbfs mapping
 *           from a PROT_NONE source. copy_folio_from_user() fails under the
 *           fault mutex, so alloc_hugetlb_folio() has already added idx 0 to
 *           the inode's resv_map and restore_reserve_on_error() then calls
 *           vma_del_reservation(). The slow-path copy fails as well, so the
 *           ioctl returns -EFAULT and idx 0 is never populated.
 * Thread B: mmap(MAP_SHARED) of the same file, which runs
 *           hugetlb_reserve_pages() under inode_lock() only.
 *
 * Detection: if B's region_chg() sees A's temporary resv_map entry, B takes
 * no reservation, and A then deletes the entry. B's mapping is left without a
 * reservation for idx 0. So while B's mapping exists and idx 0 has no page,
 * HugePages_Rsvd must be exactly one above its starting value.
 *
 * Needs: free hugepages (>= 2), and permission for userfaultfd
 * (UFFD_USER_MODE_ONLY is used, so vm.unprivileged_userfaultfd=0 is fine).
 *
 * Run: ./hugetlb_uffd_resv_race [iterations]
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "kselftest.h"

#define TEST_NAME "hugetlb reservation kept across UFFDIO_COPY vs mmap race"

#ifndef MFD_HUGETLB
#define MFD_HUGETLB 0x0004U
#endif
#ifndef UFFD_USER_MODE_ONLY
#define UFFD_USER_MODE_ONLY 1
#endif

static size_t hpsz;
static int memfd;
static atomic_int go;
static atomic_int done;
static void *map_b;
static unsigned int spin_b;

static long read_meminfo(const char *key)
{
	char line[256];
	long val = -1;
	size_t klen = strlen(key);
	FILE *f = fopen("/proc/meminfo", "r");

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		if (!strncmp(line, key, klen) && line[klen] == ':') {
			val = atol(line + klen + 1);
			break;
		}
	}
	fclose(f);
	return val;
}

/* Thread B: the racing mmap(MAP_SHARED) that reserves idx 0. */
static void *thread_b(void *arg)
{
	(void)arg;
	while (!atomic_load_explicit(&go, memory_order_acquire))
		;
	for (unsigned int i = 0; i < spin_b; i++)
		asm volatile("" ::: "memory");
	map_b = mmap(NULL, hpsz, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
	atomic_store_explicit(&done, 1, memory_order_release);
	return NULL;
}

/*
 * Exits through ksft_exit_*() on setup errors. Returns false if B's
 * mapping ended up without its reservation.
 */
static bool one_iteration(long base_rsvd, long *rsvd)
{
	struct uffdio_api api = { .api = UFFD_API };
	struct uffdio_register reg = { .mode = UFFDIO_REGISTER_MODE_MISSING };
	struct uffdio_copy copy = { 0 };
	pthread_t tid;
	bool ok = true;
	void *dst, *src;
	int uffd;

	memfd = memfd_create("resv_race", MFD_HUGETLB);
	if (memfd < 0)
		ksft_exit_fail_perror("memfd_create(MFD_HUGETLB)");

	dst = mmap(NULL, hpsz, PROT_READ | PROT_WRITE,
		   MAP_SHARED | MAP_NORESERVE, memfd, 0);
	/* PROT_NONE, so both copy_folio_from_user() attempts fail. */
	src = mmap(NULL, hpsz, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (dst == MAP_FAILED || src == MAP_FAILED)
		ksft_exit_fail_perror("mmap");

	uffd = syscall(SYS_userfaultfd, O_CLOEXEC | UFFD_USER_MODE_ONLY);
	if (uffd < 0)
		ksft_exit_skip("userfaultfd not available: %s\n",
			       strerror(errno));
	if (ioctl(uffd, UFFDIO_API, &api))
		ksft_exit_fail_perror("UFFDIO_API");
	reg.range.start = (unsigned long)dst;
	reg.range.len = hpsz;
	if (ioctl(uffd, UFFDIO_REGISTER, &reg)) {
		if (errno == EINVAL)
			ksft_exit_skip("userfaultfd does not support hugetlb\n");
		ksft_exit_fail_perror("UFFDIO_REGISTER");
	}

	atomic_store(&go, 0);
	atomic_store(&done, 0);
	map_b = MAP_FAILED;
	spin_b = rand() % 4000;
	if (pthread_create(&tid, NULL, thread_b, NULL))
		ksft_exit_fail_msg("pthread_create failed\n");

	copy.dst = (unsigned long)dst;
	copy.src = (unsigned long)src;
	copy.len = hpsz;
	atomic_store_explicit(&go, 1, memory_order_release);
	if (!ioctl(uffd, UFFDIO_COPY, &copy))
		ksft_exit_fail_msg("UFFDIO_COPY from PROT_NONE source succeeded\n");
	if (errno != EFAULT)
		ksft_exit_fail_perror("UFFDIO_COPY");

	pthread_join(tid, NULL);

	if (map_b != MAP_FAILED) {
		*rsvd = read_meminfo("HugePages_Rsvd");
		ok = *rsvd == base_rsvd + 1;
		munmap(map_b, hpsz);
	}
	close(uffd);
	munmap(dst, hpsz);
	munmap(src, hpsz);
	close(memfd);
	return ok;
}

int main(int argc, char **argv)
{
	long iters = argc > 1 ? atol(argv[1]) : 100000;
	long base_rsvd, rsvd, free_pages;

	ksft_print_header();

	hpsz = read_meminfo("Hugepagesize") * 1024;
	free_pages = read_meminfo("HugePages_Free");
	base_rsvd = read_meminfo("HugePages_Rsvd");
	if (!hpsz || free_pages < 2)
		ksft_exit_skip("need >= 2 free hugepages (Hugepagesize=%zu, free=%ld)\n",
			       hpsz, free_pages);

	ksft_set_plan(1);
	srand(getpid());

	for (long i = 0; i < iters; i++) {
		if (!one_iteration(base_rsvd, &rsvd)) {
			ksft_print_msg("iteration %ld: HugePages_Rsvd %ld, expected %ld\n",
				       i, rsvd, base_rsvd + 1);
			ksft_test_result_fail("%s\n", TEST_NAME);
			ksft_finished();
		}
	}

	ksft_print_msg("reservation kept in all %ld iterations\n", iters);
	ksft_test_result_pass("%s\n", TEST_NAME);
	ksft_finished();
}
