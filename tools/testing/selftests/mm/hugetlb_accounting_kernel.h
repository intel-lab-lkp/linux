/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _HUGETLB_ACCOUNTING_KERNEL_H
#define _HUGETLB_ACCOUNTING_KERNEL_H

#include <stdbool.h>
#include <stddef.h>

#define MAX_PIN_PAGES 8

struct kernel_subpool {
	int detached_pin_pipes[MAX_PIN_PAGES][2];
	char mount_dir[64];
	long detached_pinned;
	bool mounted;
};

struct kernel_resv_map {
	int pin_pipes[MAX_PIN_PAGES][2];
	char file_path[128];
	long allocated_pages;
	long pinned_pages;
	size_t mapped_size;
	size_t file_size;
	void *mapped_addr;
	bool shared;
	int fd;
};

struct kernel_hstate {
	int detached_pin_pipes[MAX_PIN_PAGES][2];
	unsigned long hpage_size;
	long detached_pinned;
};

struct kernel_system_state {
	struct kernel_resv_map *rm;
	struct kernel_subpool *spool;
	struct kernel_hstate *h;
};

int read_hugetlb_sysfs(unsigned long hpage_size, const char *attr,
		       unsigned long *val);
int write_hugetlb_sysfs(unsigned long hpage_size, const char *attr,
			unsigned long val);

int kernel_init_system_state(struct kernel_system_state *ksys,
			     unsigned long hpage_size, long nr_hugepages);
void kernel_cleanup_system_state(struct kernel_system_state *ksys);

int kernel_mount_subpool(struct kernel_system_state *ksys,
			 long min_hpages, long max_hpages);
int kernel_umount_subpool(struct kernel_system_state *ksys);

int kernel_create_resv_map(struct kernel_system_state *ksys);
int kernel_create_resv_map_private(struct kernel_system_state *ksys);
int kernel_destroy_resv_map(struct kernel_system_state *ksys);

int kernel_reserve_pages(struct kernel_system_state *ksys, long nr_pages);
int kernel_unreserve_pages(struct kernel_system_state *ksys, long nr_pages);
int kernel_allocate_reserved_pages(struct kernel_system_state *ksys,
				   long nr_pages);
int kernel_allocate_unreserved_pages(struct kernel_system_state *ksys,
				     long nr_pages);
int kernel_free_pages(struct kernel_system_state *ksys, long nr_pages);
int kernel_pin_pages(struct kernel_system_state *ksys, long nr_pages);
int kernel_unpin_pages(struct kernel_system_state *ksys, long nr_pages);
int kernel_unpin_detached_pages(struct kernel_system_state *ksys,
				long nr_pages);
int kernel_unallocate_to_reserve(struct kernel_system_state *ksys,
				 long nr_pages);

#endif /* _HUGETLB_ACCOUNTING_KERNEL_H */
