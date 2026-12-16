// SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
#include <stdbool.h>
#include <stddef.h>
#include <libnvme.h>

int main(void)
{
	struct nvme_fdp_stats_log fdp_log;
	struct nvme_zns_changed_zone_log zns_log;
	struct nvme_id_endurance_group_list eg_list;
	struct nvme_id_ns id_ns;
	nvme_root_t r = nvme_scan(NULL);

	if (r) {
		nvme_host_t h = nvme_first_host(r);
		nvme_subsystem_t s = h ? nvme_first_subsystem(h) : NULL;
		nvme_ctrl_t c = s ? nvme_subsystem_first_ctrl(s) : NULL;
		nvme_ns_t n = c ? nvme_ctrl_first_ns(c) : NULL;
		nvme_path_t p = c ? nvme_ctrl_first_path(c) : NULL;
		int ret;

		if (!n && p)
			n = nvme_path_get_ns(p);

		if (n && nvme_ns_get_csi(n) == NVME_CSI_ZNS) {
			nvme_get_log_zns_changed_zones(-1, nvme_ns_get_nsid(n), true, &zns_log);
			nvme_get_log_fdp_stats(-1, 1, 0, sizeof(fdp_log), &fdp_log);
		}
		ret = nvme_identify_endurance_group_list(-1, 0, &eg_list);
		if (ret > 0 && nvme_status_get_type(ret) == NVME_STATUS_TYPE_NVME &&
		    nvme_status_code_type(nvme_status_get_value(ret)) == NVME_SCT_GENERIC &&
		    nvme_status_code(nvme_status_get_value(ret)) == NVME_SC_FDP_DISABLED)
			nvme_identify_ns(-1, 1, &id_ns);
		nvme_free_tree(r);
	}
	return 0;
}
