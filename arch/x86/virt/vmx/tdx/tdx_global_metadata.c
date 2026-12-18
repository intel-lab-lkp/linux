// SPDX-License-Identifier: GPL-2.0
/*
 * Functions to read TDX global metadata.
 *
 * This file doesn't compile on its own as it lacks of inclusion
 * of SEAMCALL wrapper primitive which reads global metadata.
 * Include this file to other C file instead.
 */

static __init int get_tdx_sys_info_td_conf(struct tdx_sys_info_td_conf *td_conf)
{
	int ret;
	u64 val;
	int i;

	ret = read_sys_metadata_table(td_conf_mappings, td_conf);
	if (ret)
		return ret;

	if (td_conf->num_cpuid_config > ARRAY_SIZE(td_conf->cpuid_config_leaves))
		return -EINVAL;
	for (i = 0; i < td_conf->num_cpuid_config; i++) {
		ret = read_sys_metadata_field(TDX_FIELD_CPUID_CONFIG_LEAVES + i, &val);
		if (ret)
			return ret;
		td_conf->cpuid_config_leaves[i] = val;
	}

	if (td_conf->num_cpuid_config > ARRAY_SIZE(td_conf->cpuid_config_values))
		return -EINVAL;
	for (i = 0; i < td_conf->num_cpuid_config; i++) {
		/* Each leaf has two values, so leaf i starts at i * 2. */
		u64 cpuid_config_values_id = TDX_FIELD_CPUID_CONFIG_VALUES + i * 2;

		ret = read_sys_metadata_field(cpuid_config_values_id, &val);
		if (ret)
			return ret;
		td_conf->cpuid_config_values[i][0] = val;

		ret = read_sys_metadata_field(cpuid_config_values_id + 1, &val);
		if (ret)
			return ret;
		td_conf->cpuid_config_values[i][1] = val;
	}

	return 0;
}

static __init int get_tdx_sys_info(struct tdx_sys_info *sysinfo)
{
	int ret;

	ret = read_sys_metadata_table(version_mappings, &sysinfo->version);
	if (ret)
		return ret;

	pr_info("Module version: " TDX_VERSION_FMT "\n",
		sysinfo->version.major_version,
		sysinfo->version.minor_version,
		sysinfo->version.update_version);

	ret = read_sys_metadata_table(features_mappings, &sysinfo->features);
	if (ret)
		return ret;

	ret = read_sys_metadata_table(tdmr_mappings, &sysinfo->tdmr);
	if (ret)
		return ret;

	ret = read_sys_metadata_table(td_ctrl_mappings, &sysinfo->td_ctrl);
	if (ret)
		return ret;

	ret = get_tdx_sys_info_td_conf(&sysinfo->td_conf);
	if (ret)
		return ret;

	/*
	 * The kernel supports using TDX without DPAMT, so
	 * avoid reporting failure if it's not supported. Don't
	 * try to support buggy TDX modules that advertise
	 * DPAMT but don't expose the metadata.
	 */
	if (tdx_supports_dynamic_pamt(sysinfo)) {
		ret = read_sys_metadata_table(tdmr_dpamt_mappings, &sysinfo->tdmr);
		if (ret)
			return ret;
	}

	return 0;
}
