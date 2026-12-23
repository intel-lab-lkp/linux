/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SELFTESTS_VFIO_LIB_INCLUDE_LIBVFIO_PROCFS_H
#define SELFTESTS_VFIO_LIB_INCLUDE_LIBVFIO_PROCFS_H

#include <stdbool.h>

struct procfs_smaps_info {
	bool thp_eligible;
	bool soft_dirty;
};

int procfs_smaps_info_get(void *vaddr, struct procfs_smaps_info *info);
void procfs_clear_soft_dirty(void);

#endif /* SELFTESTS_VFIO_LIB_INCLUDE_LIBVFIO_PROCFS_H */
