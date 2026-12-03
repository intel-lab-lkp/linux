// SPDX-License-Identifier: GPL-2.0-only
/*
 * Platform driver for a RISC-V CBQRI capacity controller that backs a CPU
 * cache. The controller is described in device tree by the generic
 * "riscv,cbqri-capacity-controller" compatible together with a phandle to the
 * cache node it governs. The driver hands it to the CBQRI core, which probes
 * the capabilities register and exposes a controller that supports allocation
 * as the resctrl cache allocation resource for that cache.
 */

#include <linux/cacheinfo.h>
#include <linux/cpu.h>
#include <linux/device-id/of.h>
#include <linux/err.h>
#include <linux/ioport.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/riscv_cbqri.h>
#include <linux/types.h>

static int cbqri_capacity_of_cache(struct device *dev, u32 *cache_level,
				   u32 *cache_id)
{
	bool found = false;
	int cpu, ret;

	struct device_node *cache_np __free(device_node) =
		of_parse_phandle(dev->of_node, "riscv,cbqri-cache", 0);
	if (!cache_np)
		return dev_err_probe(dev, -EINVAL,
				     "missing riscv,cbqri-cache phandle\n");

	ret = of_property_read_u32(cache_np, "cache-level", cache_level);
	if (ret)
		return dev_err_probe(dev, ret, "%pOF: missing cache-level\n",
				     cache_np);

	if (*cache_level != 2 && *cache_level != 3)
		return dev_err_probe(dev, -EINVAL,
				     "%pOF: unsupported cache-level %u\n",
				     cache_np, *cache_level);

	/*
	 * Associate the controller with its cache instance via cacheinfo.
	 * The matching cache provides the cache id used as the resctrl
	 * domain id.
	 *
	 * Taking the first leaf at the level is sufficient because a
	 * unified cache node yields one cacheinfo leaf and
	 * cache_setup_of_node() walks one cache node per leaf past L1, so
	 * the first leaf at the level has that level's node as fw_token.
	 *
	 * get_cpu_cacheinfo_level() returns the leaf only when cacheinfo
	 * assigned it an id (CACHE_ID), which the resctrl domain id needs.
	 */
	cpus_read_lock();
	for_each_online_cpu(cpu) {
		struct cacheinfo *ci = get_cpu_cacheinfo_level(cpu, *cache_level);

		if (ci && ci->fw_token == cache_np) {
			*cache_id = ci->id;
			found = true;
			break;
		}
	}
	cpus_read_unlock();

	if (!found)
		return dev_err_probe(dev, -ENODEV,
				     "%pOF: no online hart reports an L%u cache with a cache id for this node\n",
				     cache_np, *cache_level);

	return 0;
}

static int cbqri_capacity_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cbqri_controller_info info;
	struct resource *res;
	void __iomem *base;
	u32 rcid_count, cache_level, cache_id;
	int ret;

	base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(base))
		return PTR_ERR(base);

	ret = of_property_read_u32(dev->of_node, "riscv,cbqri-rcid", &rcid_count);
	if (ret)
		return dev_err_probe(dev, ret, "missing riscv,cbqri-rcid\n");

	ret = cbqri_capacity_of_cache(dev, &cache_level, &cache_id);
	if (ret)
		return ret;

	info = (struct cbqri_controller_info) {
		.type = CBQRI_CONTROLLER_TYPE_CAPACITY,
		.base = base,
		.addr = res->start,
		.size = resource_size(res),
		.rcid_count = rcid_count,
		.cache_id = cache_id,
		.cache_level = cache_level,
		.quirks = (uintptr_t)device_get_match_data(dev),
	};

	ret = riscv_cbqri_register_cc(&info);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to register capacity controller\n");

	dev_info(dev, "registered L%u capacity controller at %pa (cache_id=%u, rcid=%u)\n",
		 cache_level, &info.addr, cache_id, rcid_count);

	return 0;
}

static const struct of_device_id cbqri_capacity_of_match[] = {
	{
		.compatible = "tenstorrent,ascalon-shared-cache-controller",
		.data = (void *)CBQRI_QUIRK_VER_0_X,
	},
	{ .compatible = "riscv,cbqri-capacity-controller" },
	{}
};
MODULE_DEVICE_TABLE(of, cbqri_capacity_of_match);

static struct platform_driver cbqri_capacity_driver = {
	.probe	= cbqri_capacity_probe,
	.driver = {
		.name		= "cbqri-capacity",
		.of_match_table	= cbqri_capacity_of_match,
		/*
		 * The controller is registered permanently into the
		 * CBQRI core for the life of the system. Block unbind
		 * so userspace cannot leave a dangling controller.
		 */
		.suppress_bind_attrs = true,
	},
};

/*
 * Register at device_initcall so probe runs before the resctrl glue's
 * late_initcall, which copies the cbqri_controllers list.
 */
builtin_platform_driver(cbqri_capacity_driver);
