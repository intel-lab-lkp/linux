// SPDX-License-Identifier: GPL-2.0
/*
 * Usage-flow tests for HugeTLB reservation and allocation accounting,
 * matching real kernel userspace-visible counters against the reference
 * model in hugetlb_accounting_model.h.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/compiler.h>
#include <linux/magic.h>
#include <linux/userfaultfd.h>
#include <mm/hugepage_settings.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

#include "kselftest_harness.h"
#include "hugetlb_accounting_kernel.h"
#include "hugetlb_accounting_model.h"

#define TEST_NR_HUGEPAGES 6L

FIXTURE(accounting)
{
	struct kernel_system_state ksys;
	struct model_system_state sys;
	unsigned long orig_nr_hugepages;
	unsigned long orig_overcommit;
	unsigned long hpage_size;
	bool settings_saved;
};

FIXTURE_VARIANT(accounting)
{
	long min_hpages;
	long max_hpages;
};

FIXTURE_VARIANT_ADD(accounting, no_subpool)
{
	.min_hpages = -1,
	.max_hpages = -1,
};

FIXTURE_VARIANT_ADD(accounting, min_zero)
{
	.min_hpages = 0,
	.max_hpages = -1,
};

FIXTURE_VARIANT_ADD(accounting, min_only)
{
	.min_hpages = 2,
	.max_hpages = -1,
};

FIXTURE_VARIANT_ADD(accounting, max_only)
{
	.min_hpages = -1,
	.max_hpages = 4,
};

FIXTURE_VARIANT_ADD(accounting, min_and_max)
{
	.min_hpages = 2,
	.max_hpages = 4,
};

static void assert_kernel_matches_model(struct __test_metadata *_metadata,
					const struct kernel_system_state *ksys,
					const struct model_system_state *sys)
{
	unsigned long hpage_size = ksys->h->hpage_size;
	unsigned long free_pages = hugetlb_free_pages(hpage_size);
	unsigned long resv = hugetlb_nr_resv_pages(hpage_size);
	unsigned long nr = hugetlb_nr_pages(hpage_size);
	unsigned long surplus;

	ASSERT_MODEL_INVARIANTS(sys);

	ASSERT_EQ(read_hugetlb_sysfs(hpage_size, "surplus_hugepages",
				     &surplus), 0);
	ASSERT_EQ(nr, (unsigned long)sys->h->nr_hugepages);
	ASSERT_EQ(free_pages, (unsigned long)model_free_hugepages(sys));
	ASSERT_EQ(resv, (unsigned long)model_resv_hugepages(sys));
	ASSERT_EQ(surplus, 0UL);
	ASSERT_EQ(free_pages - resv, (unsigned long)sys->h->system_available);

	if (ksys->spool && ksys->spool->mounted) {
		const struct model_subpool *spool = sys->spool;
		struct statfs sfs;

		ASSERT_EQ(statfs(ksys->spool->mount_dir, &sfs), 0);
		ASSERT_EQ((unsigned long)sfs.f_type,
			  (unsigned long)HUGETLBFS_MAGIC);
		ASSERT_EQ((unsigned long)sfs.f_bsize, hpage_size);

		if (!spool) {
			ASSERT_EQ(sfs.f_blocks, (fsblkcnt_t)0);
			ASSERT_EQ(sfs.f_bfree, (fsblkcnt_t)0);
			ASSERT_EQ(sfs.f_bavail, (fsblkcnt_t)0);
		} else if (spool->max_hpages != -1) {
			fsblkcnt_t expected_free =
				(fsblkcnt_t)(spool->max_hpages - spool->used);

			ASSERT_EQ(sfs.f_blocks, (fsblkcnt_t)spool->max_hpages);
			ASSERT_EQ(sfs.f_bfree, expected_free);
			ASSERT_EQ(sfs.f_bavail, expected_free);
		} else {
			ASSERT_EQ(sfs.f_blocks, (fsblkcnt_t)-1);
			ASSERT_EQ(sfs.f_bfree, (fsblkcnt_t)-1);
			ASSERT_EQ(sfs.f_bavail, (fsblkcnt_t)-1);
		}
	}

	if (ksys->rm && ksys->rm->fd >= 0 && sys->rm && sys->rm->shared) {
		struct stat st;

		ASSERT_EQ(fstat(ksys->rm->fd, &st), 0);
		ASSERT_EQ(st.st_size,
			  (off_t)((sys->rm->allocated + sys->rm->available) *
				  hpage_size));
		ASSERT_EQ(st.st_blocks,
			  (blkcnt_t)(sys->rm->allocated * (hpage_size / 512)));
	}
}

#define ASSERT_KERNEL_MATCHES_MODEL() \
	assert_kernel_matches_model(_metadata, &self->ksys, &self->sys)

FIXTURE_SETUP(accounting)
{
	int ret;

	memset(self, 0, sizeof(*self));

	if (geteuid() != 0)
		SKIP(return,
		     "Requires root to configure HugeTLB and mount hugetlbfs");

	self->hpage_size = default_huge_page_size();
	if (!self->hpage_size)
		SKIP(return, "HugeTLB not available");

	self->orig_nr_hugepages = hugetlb_nr_pages(self->hpage_size);
	ASSERT_EQ(read_hugetlb_sysfs(self->hpage_size,
				     "nr_overcommit_hugepages",
				     &self->orig_overcommit), 0);
	self->settings_saved = true;

	ret = kernel_init_system_state(&self->ksys, self->hpage_size,
				       TEST_NR_HUGEPAGES);
	if (ret == -EBUSY)
		SKIP(return, "Could not obtain clean %ld-page HugeTLB pool",
		     TEST_NR_HUGEPAGES);
	ASSERT_EQ(ret, 0);

	ASSERT_EQ(model_init_system_state(&self->sys, TEST_NR_HUGEPAGES), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

FIXTURE_TEARDOWN(accounting)
{
	bool has_pool = self->ksys.h;

	EXPECT_EQ(self->sys.spool, NULL);
	EXPECT_EQ(self->ksys.spool, NULL);
	EXPECT_EQ(self->ksys.rm, NULL);

	kernel_cleanup_system_state(&self->ksys);

	if (self->sys.h) {
		EXPECT_EQ(model_resv_hugepages(&self->sys), 0L);
		EXPECT_EQ(model_free_hugepages(&self->sys), TEST_NR_HUGEPAGES);
		EXPECT_EQ(self->sys.h->allocated, 0L);
		free(self->sys.h);
	}

	if (has_pool) {
		EXPECT_EQ(hugetlb_nr_resv_pages(self->hpage_size), 0UL);
		EXPECT_EQ(hugetlb_free_pages(self->hpage_size),
			  (unsigned long)TEST_NR_HUGEPAGES);
	}

	if (self->settings_saved) {
		write_hugetlb_sysfs(self->hpage_size, "nr_overcommit_hugepages",
				    self->orig_overcommit);
		hugetlb_set_nr_pages(self->hpage_size, self->orig_nr_hugepages);
	}
}

/*
 * Basic reservation lifecycle across all subpool variants: reserve within
 * min_size, full unreserve back to zero, and mapping/subpool teardown.
 */
TEST_F(accounting, reserve_and_unreserve)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Reserve 1 page (within min_size floor when min_hpages == 2). */
	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Full unreserve back to 0 refills the subpool floor cleanly. */
	ASSERT_EQ(kernel_unreserve_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_unreserve_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Extending a reservation above the subpool min_size floor draws additional
 * pages from the global pool, and destroying the mapping directly releases
 * all reserved pages while restoring the subpool floor.
 */
TEST_F(accounting, reserve_extend_and_destroy)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Reserve 1 page, then extend by 2 (3 total: draws above floor). */
	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 2), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 2), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Destroying the resv_map releases all 3 reserved pages. */
	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test partial unreservation across all subpool variants. Dropping part of a
 * reservation while pages remain reserved must cap subpool minimum-size
 * refills to the remaining deficit rather than leaking global reservations.
 */
TEST_F(accounting, partial_unreserve)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Reserve 3 pages (draws above min_size floor when min_hpages == 2). */
	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 3), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 3), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Partial unreserve of 2 pages leaves 1 reserved and refills floor. */
	ASSERT_EQ(kernel_unreserve_pages(&self->ksys, 2), 0);
	ASSERT_EQ(action_unreserve_pages(&self->sys, 2), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Destroying the resv_map releases the remaining reserved page. */
	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test reservation OOM. Rollback failing against either the subpool
 * maximum ceiling or global availability should leave all counters intact.
 */
TEST_F(accounting, reserve_oom_preserves_state)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	if (variant->max_hpages != -1) {
		long over_max = variant->max_hpages + 1;

		ASSERT_EQ(kernel_reserve_pages(&self->ksys, over_max), -ENOMEM);
		ASSERT_EQ(action_reserve_pages(&self->sys, over_max), -ENOMEM);
		ASSERT_KERNEL_MATCHES_MODEL();
	}

	ASSERT_EQ(kernel_reserve_pages(&self->ksys, TEST_NR_HUGEPAGES + 1),
		  -ENOMEM);
	ASSERT_EQ(action_reserve_pages(&self->sys, TEST_NR_HUGEPAGES + 1),
		  -ENOMEM);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Basic reserved allocation and free lifecycle across all subpool variants:
 * allocate within min_size, full free back to zero, and teardown.
 */
TEST_F(accounting, allocate_and_free_reserved)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Reserve and allocate 1 page (within min_size floor when min == 2). */
	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
	ASSERT_EQ(kernel_allocate_reserved_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_allocate_reserved_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Freeing the allocated page restores the subpool floor cleanly. */
	ASSERT_EQ(kernel_free_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_free_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Allocating reserved pages above the subpool min_size floor draws additional
 * pages from the global pool, and freeing all allocated pages restores the
 * full floor.
 */
TEST_F(accounting, allocate_above_floor_and_free)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Reserve and allocate 1 page, then 2 more (3 total: above floor). */
	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
	ASSERT_EQ(kernel_allocate_reserved_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_allocate_reserved_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 2), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 2), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
	ASSERT_EQ(kernel_allocate_reserved_pages(&self->ksys, 2), 0);
	ASSERT_EQ(action_allocate_reserved_pages(&self->sys, 2), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Freeing all 3 allocated pages restores the full floor. */
	ASSERT_EQ(kernel_free_pages(&self->ksys, 3), 0);
	ASSERT_EQ(action_free_pages(&self->sys, 3), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test tearing down a mapping that has both allocated pages and unconsumed
 * reservations. Destroying the mapping releases both the allocated pages and
 * the remaining unconsumed reservations together and restores the subpool
 * floor.
 */
TEST_F(accounting, destroy_mixed_allocated_and_reserved)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Reserve 3 pages, allocate 1 (2 unallocated reservations remain). */
	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 3), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 3), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
	ASSERT_EQ(kernel_allocate_reserved_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_allocate_reserved_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Destroying resv_map frees allocated and reserved pages together. */
	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test partial truncate while pages remain allocated. Freeing unallocated
 * reservations while allocated pages still satisfy part of the subpool minimum
 * floor must cap subpool reserve refills to the remaining deficit rather than
 * leaking global reservations.
 */
TEST_F(accounting, partial_truncate_with_allocated)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Reserve 3 pages, allocate 1 (2 unallocated reservations remain). */
	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 3), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 3), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
	ASSERT_EQ(kernel_allocate_reserved_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_allocate_reserved_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Partial truncate drops 2 unallocated slots; 1 stays allocated. */
	ASSERT_EQ(kernel_unreserve_pages(&self->ksys, 2), 0);
	ASSERT_EQ(action_unreserve_pages(&self->sys, 2), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Freeing the remaining allocated page restores the full floor. */
	ASSERT_EQ(kernel_free_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_free_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test basic unreserved allocation within the subpool minimum-size floor
 * (when min_hpages == 2) and full free across all subpool variants.
 */
TEST_F(accounting, unreserved_alloc_and_free)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Allocate 1 page unreserved (within floor when min_hpages == 2). */
	ASSERT_EQ(kernel_allocate_unreserved_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_allocate_unreserved_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Free the allocated page: subpool floor is restored cleanly. */
	ASSERT_EQ(kernel_free_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_free_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test unreserved allocation crossing above a partially depleted subpool
 * minimum-size floor and restoring the full floor when freed.
 */
TEST_F(accounting, unreserved_alloc_above_floor_and_free)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Allocate 1 page unreserved (within floor when min_hpages == 2). */
	ASSERT_EQ(kernel_allocate_unreserved_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_allocate_unreserved_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Allocate 2 more pages unreserved (3 total: crosses above floor). */
	ASSERT_EQ(kernel_allocate_unreserved_pages(&self->ksys, 2), 0);
	ASSERT_EQ(action_allocate_unreserved_pages(&self->sys, 2), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Free all 3 allocated pages: restores the full subpool floor. */
	ASSERT_EQ(kernel_free_pages(&self->ksys, 3), 0);
	ASSERT_EQ(action_free_pages(&self->sys, 3), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test partial freeing of unreservedly allocated folios while another folio
 * still satisfies part of the minimum-size floor. Subpool floor refill must
 * be capped to the remaining deficit below min_size.
 */
TEST_F(accounting, unreserved_partial_free)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Allocate 3 pages unreserved (draws above min_hpages == 2 floor). */
	ASSERT_EQ(kernel_allocate_unreserved_pages(&self->ksys, 3), 0);
	ASSERT_EQ(action_allocate_unreserved_pages(&self->sys, 3), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Free 2 pages while 1 remains allocated: floor refill is capped. */
	ASSERT_EQ(kernel_free_pages(&self->ksys, 2), 0);
	ASSERT_EQ(action_free_pages(&self->sys, 2), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Free the remaining 1 page: restores the full subpool floor. */
	ASSERT_EQ(kernel_free_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_free_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test unreserved allocation ceiling enforcement and atomic failure
 * preservation against both the subpool maximum ceiling and global
 * availability.
 */
TEST_F(accounting, unreserved_alloc_oom)
{
	long limit = variant->max_hpages != -1 ?
		     min(variant->max_hpages, TEST_NR_HUGEPAGES) :
		     TEST_NR_HUGEPAGES;

	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Allocate up to the exact subpool or global ceiling. */
	ASSERT_EQ(kernel_allocate_unreserved_pages(&self->ksys, limit), 0);
	ASSERT_EQ(action_allocate_unreserved_pages(&self->sys, limit), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Exceeding max_hpages or system_available by 1 fails atomically. */
	ASSERT_EQ(kernel_allocate_unreserved_pages(&self->ksys, 1), -ENOSPC);
	ASSERT_EQ(action_allocate_unreserved_pages(&self->sys, 1), -ENOSPC);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Free all allocated pages: subpool floor returns cleanly. */
	ASSERT_EQ(kernel_free_pages(&self->ksys, limit), 0);
	ASSERT_EQ(action_free_pages(&self->sys, limit), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test unreserved allocation failing due to global HugeTLB exhaustion while
 * the subpool still has quota available (used_hpages < max_hpages) and its
 * minimum reserve floor is already drained. On failure, alloc_hugetlb_folio()
 * must undo the subpool usage charge taken before global allocation failed.
 */
TEST_F(accounting, unreserved_alloc_global_oom)
{
	long floor = variant->min_hpages > 0 ? variant->min_hpages : 0;
	long outside_pages = TEST_NR_HUGEPAGES - floor;
	size_t outside_len;
	void *outside;

	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Drain subpool min_size reserves so the next alloc needs global. */
	if (floor > 0) {
		ASSERT_EQ(kernel_allocate_unreserved_pages(&self->ksys, floor),
			  0);
		ASSERT_EQ(action_allocate_unreserved_pages(&self->sys, floor),
			  0);
		ASSERT_KERNEL_MATCHES_MODEL();
	}

	/* Exhaust all remaining global hugepages outside the subpool. */
	outside_len = (size_t)outside_pages * self->hpage_size;
	outside = mmap(NULL, outside_len, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB, -1, 0);
	ASSERT_NE(outside, MAP_FAILED);

	/*
	 * Subpool quota still has room (used_hpages < max_hpages), so
	 * hugepage_subpool_get_pages() succeeds and global allocation fails.
	 */
	ASSERT_EQ(kernel_allocate_unreserved_pages(&self->ksys, 1), -ENOSPC);

	ASSERT_EQ(munmap(outside, outside_len), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	if (floor > 0) {
		ASSERT_EQ(kernel_free_pages(&self->ksys, floor), 0);
		ASSERT_EQ(action_free_pages(&self->sys, floor), 0);
		ASSERT_KERNEL_MATCHES_MODEL();
	}

	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test basic open-mapping pinning and unpinning of a faulted shared
 * folio: reserve, fault, pin, and unpin 1 page while the mapping is
 * open without altering reservation or allocation counters.
 */
TEST_F(accounting, shared_pin_and_unpin)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_allocate_reserved_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_allocate_reserved_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_pin_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_pin_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_unpin_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_unpin_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test pinned shared folio outliving file close and unlink while the
 * subpool remains mounted. The detached folio stays accounted against the
 * subpool until unpinned, at which point it refills the subpool floor.
 */
TEST_F(accounting, shared_pin_outlives_file)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Reserve, fault, and pin 1 page. */
	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_allocate_reserved_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_allocate_reserved_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_pin_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_pin_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Close + unlink: folio survives as detached pin on mounted subpool. */
	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Unpin detached folio: frees folio and refills subpool floor. */
	ASSERT_EQ(kernel_unpin_detached_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_unpin_detached_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test pinned shared folio outliving close, unlink, and umount. Unmounting
 * immediately releases remaining subpool minimum reserves while the subpool
 * object stays alive until the final pinned folio is released.
 */
TEST_F(accounting, shared_pin_outlives_umount)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Reserve, fault, and pin 1 page. */
	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_allocate_reserved_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_allocate_reserved_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_pin_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_pin_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Close + unlink: page 0 survives as detached pin in pipe. */
	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Unmount defers releasing subpool reserves while a pin remains. */
	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Unpin releases the folio, subpool reserves, and final subpool ref. */
	ASSERT_EQ(kernel_unpin_detached_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_unpin_detached_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test unallocating an unpinned private folio back into its mapping
 * reservation, verifying that the restored reservation can be re-faulted
 * and that mapping teardown releases a restored reservation cleanly.
 */
TEST_F(accounting, unallocate_to_reserve)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map_private(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map_private(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
	ASSERT_EQ(kernel_allocate_reserved_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_allocate_reserved_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Unpinned unallocate-to-reserve restores reservation to resv_map. */
	ASSERT_EQ(kernel_unallocate_to_reserve(&self->ksys, 1), 0);
	ASSERT_EQ(action_unallocate_to_reserve(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/*
	 * Re-fault from the restored reservation and unallocate again so
	 * teardown directly tests releasing a restored reservation.
	 */
	ASSERT_EQ(kernel_allocate_reserved_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_allocate_reserved_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
	ASSERT_EQ(kernel_unallocate_to_reserve(&self->ksys, 1), 0);
	ASSERT_EQ(action_unallocate_to_reserve(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test unallocating a pinned private folio. Unallocating a pinned folio
 * must not restore a reservation because the physical folio remains in use
 * until the pin is dropped.
 */
TEST_F(accounting, unallocate_to_reserve_pinned)
{
	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map_private(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map_private(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_reserve_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_reserve_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
	ASSERT_EQ(kernel_allocate_reserved_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_allocate_reserved_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
	ASSERT_EQ(kernel_pin_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_pin_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Pinned unallocate-to-reserve must not restore reservation. */
	ASSERT_EQ(kernel_unallocate_to_reserve(&self->ksys, 1), 0);
	ASSERT_EQ(action_unallocate_to_reserve(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Closing VMA detaches the pinned folio. */
	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	/* Releasing the detached pin before unmount isolates underflow. */
	ASSERT_EQ(kernel_unpin_detached_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_unpin_detached_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

#define COW_RACE_ITERS 1000

struct mmap_lock_hammer_ctx {
	bool stop;
};

static void *mmap_lock_hammer_fn(void *arg)
{
	struct mmap_lock_hammer_ctx *ctx = arg;
	void *p;

	while (!READ_ONCE(ctx->stop)) {
		p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p != MAP_FAILED)
			munmap(p, 4096);
	}

	return NULL;
}

/*
 * Test failed CoW allocation rollback on a MAP_PRIVATE|MAP_NORESERVE mapping.
 * Concurrent mmap/munmap in a worker thread contends on mmap_write_lock so
 * hugetlb_wp() under FAULT_FLAG_VMA_LOCK hits VM_FAULT_RETRY in
 * __vmf_anon_prepare() after alloc_hugetlb_folio() already consumed a subpool
 * reserve. Rollback via restore_reserve_on_error() must return the subpool
 * reservation rather than leaking it as a global reservation.
 */
TEST_F(accounting, private_unreserved_alloc_rollback)
{
	struct mmap_lock_hammer_ctx ctx;
	pthread_t worker;
	void *addr;
	long i;

	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_create_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_create_resv_map(&self->sys), 0);
	ASSERT_EQ(kernel_allocate_unreserved_pages(&self->ksys, 1), 0);
	ASSERT_EQ(action_allocate_unreserved_pages(&self->sys, 1), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ctx.stop = false;
	ASSERT_EQ(pthread_create(&worker, NULL, mmap_lock_hammer_fn, &ctx), 0);

	for (i = 0; i < COW_RACE_ITERS; i++) {
		addr = mmap(NULL, self->hpage_size, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_NORESERVE, self->ksys.rm->fd, 0);
		ASSERT_NE(addr, MAP_FAILED);

		ASSERT_EQ(READ_ONCE(*(char *)addr), 0);
		WRITE_ONCE(*(char *)addr, 1);

		ASSERT_EQ(munmap(addr, self->hpage_size), 0);
	}

	WRITE_ONCE(ctx.stop, true);
	ASSERT_EQ(pthread_join(worker, NULL), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_destroy_resv_map(&self->ksys), 0);
	ASSERT_EQ(action_destroy_resv_map(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

/*
 * Test failed unreserved allocation rollback on a MAP_SHARED|MAP_NORESERVE
 * mapping. A failing UFFDIO_COPY (invalid src) allocates a folio from the
 * subpool minimum reserve and rolls it back via restore_reserve_on_error();
 * rollback must return the reservation to the subpool rather than leaking a
 * global reservation or subpool usage.
 */
TEST_F(accounting, shared_unreserved_alloc_rollback)
{
	struct uffdio_register uffd_reg = { 0 };
	struct uffdio_copy uffd_copy = { 0 };
	struct uffdio_api uffd_api = { 0 };
	char file_path[128];
	long nr_rollbacks;
	void *addr;
	long uffd;
	long i;
	int fd;

	uffd = syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK);
	if (uffd < 0)
		SKIP(return, "userfaultfd not available");

	uffd_api.api = UFFD_API;
	ASSERT_EQ(ioctl(uffd, UFFDIO_API, &uffd_api), 0);

	ASSERT_EQ(kernel_mount_subpool(&self->ksys, variant->min_hpages,
				       variant->max_hpages), 0);
	ASSERT_EQ(action_create_subpool(&self->sys, variant->min_hpages,
					variant->max_hpages), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	snprintf(file_path, sizeof(file_path), "%s/shared_rollback",
		 self->ksys.spool->mount_dir);
	fd = open(file_path, O_CREAT | O_RDWR, 0600);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(ftruncate(fd, (off_t)self->hpage_size), 0);

	addr = mmap(NULL, self->hpage_size, PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_NORESERVE, fd, 0);
	ASSERT_NE(addr, MAP_FAILED);
	ASSERT_KERNEL_MATCHES_MODEL();

	uffd_reg.range.start = (unsigned long)addr;
	uffd_reg.range.len = self->hpage_size;
	uffd_reg.mode = UFFDIO_REGISTER_MODE_MISSING;
	ASSERT_EQ(ioctl(uffd, UFFDIO_REGISTER, &uffd_reg), 0);

	/*
	 * Trigger enough failed allocations to drain the subpool minimum
	 * floor if rollback fails to return subpool reserves.
	 */
	nr_rollbacks = variant->min_hpages > 0 ? variant->min_hpages : 1;
	for (i = 0; i < nr_rollbacks; i++) {
		uffd_copy.dst = (unsigned long)addr;
		uffd_copy.src = 0;
		uffd_copy.len = self->hpage_size;
		uffd_copy.mode = 0;
		ASSERT_EQ(ioctl(uffd, UFFDIO_COPY, &uffd_copy), -1);
		ASSERT_EQ(errno, EFAULT);
		ASSERT_KERNEL_MATCHES_MODEL();
	}

	ASSERT_EQ(close(uffd), 0);
	ASSERT_EQ(munmap(addr, self->hpage_size), 0);
	ASSERT_EQ(close(fd), 0);
	ASSERT_EQ(unlink(file_path), 0);
	ASSERT_KERNEL_MATCHES_MODEL();

	ASSERT_EQ(kernel_umount_subpool(&self->ksys), 0);
	ASSERT_EQ(action_remove_subpool(&self->sys), 0);
	ASSERT_KERNEL_MATCHES_MODEL();
}

TEST_HARNESS_MAIN
