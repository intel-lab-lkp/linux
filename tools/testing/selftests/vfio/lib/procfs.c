// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libvfio.h>

/**
 * procfs_smaps_info_get() - Read smaps metadata for the VMA containing @vaddr
 * @vaddr: Virtual address inside the target VMA of the current process.
 * @info: Output structure populated with parsed smaps fields.
 *
 * Parse /proc/self/smaps for the VMA covering @vaddr and populate @info
 * (THPeligible and whether the "sd" soft-dirty flag is present in VmFlags).
 *
 * Return: 0 on success, -errno if /proc/self/smaps cannot be opened (e.g.
 * -ENOENT when procfs smaps is unavailable), or -EINVAL if no matching VMA
 * with a VmFlags line was found.
 */
int procfs_smaps_info_get(void *vaddr, struct procfs_smaps_info *info)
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

/**
 * procfs_clear_soft_dirty() - Clear soft-dirty tracking on all current VMAs
 *
 * Write "4" to /proc/self/clear_refs to clear soft-dirty bits across the
 * current process's mappings. See Documentation/admin-guide/mm/soft-dirty.rst.
 */
void procfs_clear_soft_dirty(void)
{
	int fd;

	fd = open("/proc/self/clear_refs", O_WRONLY);
	VFIO_ASSERT_GE(fd, 0);
	VFIO_ASSERT_EQ(write(fd, "4\n", 2), 2);
	VFIO_ASSERT_EQ(close(fd), 0);
}
