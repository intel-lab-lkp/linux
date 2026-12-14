// SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
#include <stddef.h>
#include <libnvme.h>

int main(void)
{
	struct nvme_fdp_stats_log fdp_log;
	struct nvme_zns_changed_zone_log zns_log;
	nvme_root_t r = nvme_scan(NULL);

	if (r) {
		nvme_host_t h = nvme_first_host(r);
		nvme_subsystem_t s = h ? nvme_first_subsystem(h) : NULL;
		nvme_ctrl_t c = s ? nvme_subsystem_first_ctrl(s) : NULL;
		nvme_ns_t n = c ? nvme_ctrl_first_ns(c) : NULL;

		if (n && nvme_ns_get_csi(n) == NVME_CSI_ZNS) {
			nvme_get_log_zns_changed_zones(-1, nvme_ns_get_nsid(n), true, &zns_log);
			nvme_get_log_fdp_stats(-1, 1, 0, sizeof(fdp_log), &fdp_log);
		}
		nvme_free_tree(r);
	}
	return 0;
}
