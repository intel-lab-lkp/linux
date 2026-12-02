// SPDX-License-Identifier: GPL-2.0-only
/*
 * Architecture-neutral external memory (extmem) boot carving.
 */

#define pr_fmt(fmt) "extmem: " fmt

#include <linux/align.h>
#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/ctype.h>
#include <linux/err.h>
#include <linux/extmem.h>
#include <linux/init.h>
#include <linux/ioport.h>
#include <linux/kexec_handover.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/log2.h>
#include <linux/memblock.h>
#include <linux/memory.h>
#include <linux/memory_hotplug.h>
#include <linux/memregion.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/nodemask.h>
#include <linux/numa.h>
#include <linux/pgtable.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/string.h>

#include "extmem.h"
#include "mm_init.h"

#define EXTMEM_MAX_RANGES	8
#define EXTMEM_MIN_ALIGN	BIT_ULL(SECTION_SIZE_BITS)
#define EXTMEM_ALL_NODES	MAX_NUMNODES

struct extmem_rule {
	int nid;
	phys_addr_t size;
	phys_addr_t align;
	phys_addr_t keep;
};

static struct extmem_rule extmem_rules[EXTMEM_MAX_REGIONS] __initdata;
static unsigned int extmem_nr_rules __initdata;

struct extmem_region extmem_regions[EXTMEM_MAX_REGIONS] __initdata;
unsigned int extmem_nr_regions __initdata;

/*
 * Parse [<nid>|all:]<size|max>[:<align>][:keep=<keep_size>]
 */
static int __init extmem_parse_one(char *s)
{
	struct extmem_rule rule = {
		.nid = NUMA_NO_NODE,
		.align = EXTMEM_MIN_ALIGN,
	};
	char *colon, *endp;

	if (!*s)
		return -EINVAL;
	if (extmem_nr_rules >= ARRAY_SIZE(extmem_rules))
		return -ENOSPC;

	colon = isdigit(*s) ? strchr(s, ':') : NULL;
	if (str_has_prefix(s, "all:")) {
		rule.nid = EXTMEM_ALL_NODES;
		s += 4;
	} else if (colon) {
		unsigned int nid;
		int ret;

		*colon = '\0';
		ret = kstrtouint(s, 10, &nid);
		*colon = ':';
		if (!ret) {
			if (nid < MAX_NUMNODES) {
				rule.nid = (int)nid;
				s = colon + 1;
			} else if (nid < EXTMEM_MIN_ALIGN) {
				return -EINVAL;
			}
		}
	}

	if (str_has_prefix(s, "max") && (s[3] == ':' || s[3] == '\0')) {
		rule.size = PHYS_ADDR_MAX;
		s += 3;
	} else {
		rule.size = memparse(s, &endp);
		if (endp == s || !rule.size || rule.size == PHYS_ADDR_MAX)
			return -EINVAL;
		s = endp;
	}

	if (*s == ':' && !str_has_prefix(s + 1, "keep=")) {
		s++;
		rule.align = memparse(s, &endp);
		if (endp == s || !is_power_of_2(rule.align) ||
		    rule.align < EXTMEM_MIN_ALIGN)
			return -EINVAL;
		s = endp;
	}

	if (str_has_prefix(s, ":keep=")) {
		s += 6;
		rule.keep = memparse(s, &endp);
		if (endp == s || !rule.keep)
			return -EINVAL;
		s = endp;
	}

	if (*s != '\0')
		return -EINVAL;
	if (rule.size == PHYS_ADDR_MAX) {
		if (!rule.keep &&
		    (rule.nid <= 0 || rule.nid == EXTMEM_ALL_NODES))
			return -EINVAL;
	} else if (!IS_ALIGNED(rule.size, rule.align)) {
		return -EINVAL;
	}

	extmem_rules[extmem_nr_rules++] = rule;
	return 0;
}

static int __init early_extmem(char *p)
{
	unsigned int orig_nr_rules = extmem_nr_rules;
	char *tok;
	int err;

	if (!p)
		return -EINVAL;

	while ((tok = strsep(&p, ",")) != NULL) {
		err = extmem_parse_one(tok);
		if (err) {
			extmem_nr_rules = orig_nr_rules;
			pr_err("invalid extmem option '%s' (%pe)\n",
			       tok, ERR_PTR(err));
			return err;
		}
	}

	/*
	 * Place pre-SRAT memblock allocations bottom-up (like movable_node)
	 * so early page tables stay in low RAM rather than fragmenting the
	 * top of a NUMA node before extmem_init() runs.
	 */
	if (extmem_nr_rules && !is_kho_boot()) {
		memblock_set_bottom_up(true);
		arch_boot_carveout_enable();
	}

	return 0;
}
early_param("extmem", early_extmem);

static int __init extmem_find_keep_end(int nid, phys_addr_t keep,
				       phys_addr_t *keep_end)
{
	phys_addr_t start, end, rem = keep;
	u64 i;

	__for_each_mem_range(i, &memblock.memory, NULL, nid, MEMBLOCK_HOTPLUG,
			     &start, &end, NULL) {
		if (rem <= end - start) {
			*keep_end = start + rem;
			return 0;
		}
		rem -= end - start;
	}

	return -ENOSPC;
}

int __init extmem_commit_regions(unsigned int nr, const char *verb)
{
	struct extmem_region *regs = &extmem_regions[extmem_nr_regions];
	struct memblock_region *r;
	unsigned int i;
	u64 hotplug = 0;

	BUILD_BUG_ON(EXTMEM_MAX_REGIONS > BITS_PER_LONG_LONG);

	for (i = 0; i < nr; i++) {
		if (!numa_valid_node(regs[i].nid) ||
		    !node_possible(regs[i].nid))
			regs[i].nid = max(phys_to_target_node(regs[i].base), 0);

		for_each_mem_region(r) {
			if (memblock_addrs_overlap(regs[i].base, regs[i].size,
						   r->base, r->size) &&
			    memblock_is_hotpluggable(r)) {
				hotplug |= BIT_ULL(i);
				break;
			}
		}

		if (memblock_remove(regs[i].base, regs[i].size)) {
			while (i--)
				memblock_add_node(regs[i].base, regs[i].size,
						  regs[i].nid,
						  (hotplug & BIT_ULL(i)) ?
						  MEMBLOCK_HOTPLUG :
						  MEMBLOCK_NONE);
			return -ENOMEM;
		}
	}

	for (i = 0; i < nr; i++) {
		phys_addr_t end = regs[i].base + regs[i].size - 1;

		arch_boot_carveout_early(regs[i].base, regs[i].size);
		memory_block_advise_max_size(BIT_ULL(__ffs64(regs[i].base |
							     regs[i].size)));
		pr_info("%s [%pa-%pa] (%llu MiB) on node %d\n",
			verb, &regs[i].base, &end,
			(u64)(regs[i].size / SZ_1M), regs[i].nid);
	}
	extmem_nr_regions += nr;

	return 0;
}

static void __init extmem_carve_node(int nid, const struct extmem_rule *rule)
{
	unsigned int flags = MEMBLOCK_CONTIG_TOP_DOWN |
			     MEMBLOCK_CONTIG_INCLUDE_HOTPLUG;
	struct memblock_contig_range cands[EXTMEM_MAX_RANGES];
	phys_addr_t high_min = SZ_4G, keep_end;
	int max_ranges, nr, k;
	char scope[16];

	if (extmem_nr_regions >= EXTMEM_MAX_REGIONS)
		return;
	if (rule->size == PHYS_ADDR_MAX)
		flags |= MEMBLOCK_CONTIG_ALLOW_PARTIAL;
	max_ranges = min_t(unsigned int, EXTMEM_MAX_RANGES,
			   EXTMEM_MAX_REGIONS - extmem_nr_regions);

	if (nid == NUMA_NO_NODE)
		strscpy(scope, "system", sizeof(scope));
	else
		snprintf(scope, sizeof(scope), "node %d", nid);

	if (rule->keep) {
		if (extmem_find_keep_end(nid, rule->keep, &keep_end)) {
			pr_info("%s has less than %llu MiB, skipping\n",
				scope, (u64)(rule->keep / SZ_1M));
			return;
		}
		high_min = max(high_min, keep_end);
	}

	nr = memblock_reserve_contig_multi(rule->size, rule->align, rule->align,
					   high_min, nid, flags, cands,
					   max_ranges);
	if (nr < 0) {
		pr_err("failed to carve on %s above %pa (%pe)\n",
		       scope, &high_min, ERR_PTR(nr));
		return;
	}
	if (!nr) {
		pr_info("%s has no carvable memory above %pa\n",
			scope, &high_min);
		return;
	}

	for (k = 0; k < nr; k++) {
		memblock_phys_free(cands[k].base, cands[k].size);
		extmem_regions[extmem_nr_regions + k] = (struct extmem_region) {
			.base = cands[k].base,
			.size = cands[k].size,
			.align = rule->align,
			.nid = cands[k].nid,
		};
	}

	if (extmem_commit_regions(nr, "carved"))
		pr_err("failed to remove carved range on %s\n", scope);
}

void __init extmem_init(void)
{
	unsigned long orig_end_pfn = PFN_DOWN(memblock_end_of_DRAM());
	unsigned long new_end_pfn;
	unsigned int i, j;
	int nid;

	/*
	 * Must run before kho_memory_init_early() so revived extmem regions
	 * are removed from memblock before kho_discover_noprsrv() scans it.
	 */
	if (is_kho_boot()) {
		if (extmem_kho_revive() == -ENOENT && extmem_nr_rules)
			pr_warn("ignoring extmem= on KHO boot without preserved state\n");
		goto refresh_end;
	}

	if (!extmem_nr_rules)
		return;

	memblock_set_bottom_up(false);

	for (i = 0; i < extmem_nr_rules; i++) {
		struct extmem_rule *rule = &extmem_rules[i];

		if (rule->nid != EXTMEM_ALL_NODES) {
			if (rule->nid == NUMA_NO_NODE ||
			    node_possible(rule->nid))
				extmem_carve_node(rule->nid, rule);
			continue;
		}

		for_each_node_mask(nid, node_possible_map) {
			unsigned long start_pfn, end_pfn;

			get_pfn_range_for_nid(nid, &start_pfn, &end_pfn);
			if (start_pfn >= end_pfn)
				continue;

			for (j = 0; j < extmem_nr_rules; j++)
				if (extmem_rules[j].nid == nid)
					break;
			if (j == extmem_nr_rules)
				extmem_carve_node(nid, rule);
		}
	}

refresh_end:
	if (!extmem_nr_regions)
		return;
	new_end_pfn = PFN_DOWN(memblock_end_of_DRAM());
	if (new_end_pfn < orig_end_pfn) {
		max_pfn = new_end_pfn;
		max_low_pfn = new_end_pfn;
	}
}

void __init extmem_unmap_regions(void)
{
	unsigned int i, dst = 0;

	for (i = 0; i < extmem_nr_regions; i++) {
		struct extmem_region *reg = &extmem_regions[i];
		phys_addr_t end = reg->base + reg->size - 1;
		int err;

		err = arch_boot_carveout_unmap(reg->base, reg->size);
		if (err) {
			pr_err("failed to unmap [%pa-%pa]: %pe\n",
			       &reg->base, &end, ERR_PTR(err));
			continue;
		}

		extmem_regions[dst++] = *reg;
	}
	extmem_nr_regions = dst;
}

static unsigned int __init extmem_region_align(phys_addr_t align)
{
	if (!has_transparent_hugepage())
		return PAGE_SIZE;
	if (IS_ENABLED(CONFIG_HAVE_ARCH_TRANSPARENT_HUGEPAGE_PUD) &&
	    align >= PUD_SIZE && (u64)PUD_SIZE <= UINT_MAX)
		return (unsigned int)PUD_SIZE;
	return PMD_SIZE;
}

static int __init extmem_publish_regions(void)
{
	unsigned int i;

	for (i = 0; i < extmem_nr_regions; i++) {
		struct extmem_region *reg = &extmem_regions[i];
		struct resource res = DEFINE_RES_MEM_NAMED(reg->base, reg->size,
							   "External Memory");
		struct memregion_info mri = {
			.target_node = reg->nid,
			.range = { .start = res.start, .end = res.end },
			.align = extmem_region_align(reg->align),
		};
		struct platform_device *pdev;
		int id, err;

		release_mem_region_adjustable(reg->base, reg->size);

		id = memregion_alloc(GFP_KERNEL);
		if (id < 0) {
			pr_err("failed to allocate memregion ID for %pr: %pe\n",
			       &res, ERR_PTR(id));
			continue;
		}

		pdev = platform_device_alloc("extmem", id);
		if (!pdev) {
			memregion_free(id);
			continue;
		}

		set_dev_node(&pdev->dev, numa_map_to_online_node(reg->nid));
		err = platform_device_add_resources(pdev, &res, 1);
		if (!err)
			err = platform_device_add_data(pdev, &mri, sizeof(mri));
		if (!err)
			err = platform_device_add(pdev);
		if (err) {
			pr_err("failed to register extmem.%d for %pr: %pe\n",
			       id, &res, ERR_PTR(err));
			platform_device_put(pdev);
			memregion_free(id);
		}
	}

	return 0;
}
core_initcall(extmem_publish_regions);
