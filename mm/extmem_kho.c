// SPDX-License-Identifier: GPL-2.0-only
/*
 * Kexec HandOver (KHO) preservation for external memory (extmem) regions.
 */

#define pr_fmt(fmt) "extmem: " fmt

#include <linux/align.h>
#include <linux/bits.h>
#include <linux/err.h>
#include <linux/extmem.h>
#include <linux/init.h>
#include <linux/kexec_handover.h>
#include <linux/kho/abi/extmem.h>
#include <linux/log2.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/numa.h>
#include <linux/overflow.h>
#include <linux/printk.h>
#include <linux/sizes.h>

#include "extmem.h"

static_assert(struct_size_t(struct kho_extmem_ser, regions,
			    EXTMEM_MAX_REGIONS) <= PAGE_SIZE);

static phys_addr_t extmem_kho_in_ser_phys __initdata;

bool __init extmem_kho_early_active(void)
{
	return kho_early_has_subtree(EXTMEM_KHO_ENTRY_NAME);
}

static bool __init extmem_kho_is_ram(phys_addr_t base, phys_addr_t size)
{
	phys_addr_t end, rstart, rend;
	u64 i;

	if (!size || check_add_overflow(base, size, &end))
		return false;

	__for_each_mem_range(i, &memblock.memory, NULL, NUMA_NO_NODE,
			     MEMBLOCK_HOTPLUG, &rstart, &rend, NULL) {
		if (rstart > base)
			break;
		base = max(base, rend);
		if (base >= end)
			return true;
	}

	return false;
}

static int __init extmem_kho_validate_region(const struct kho_extmem_ser *ser,
					     unsigned int idx,
					     phys_addr_t ser_phys)
{
	const struct kho_extmem_region_ser *r = &ser->regions[idx];
	u64 base = r->base, size = r->size;
	unsigned int j;

	if (r->align_shift < SECTION_SIZE_BITS ||
	    r->align_shift >= sizeof(phys_addr_t) * BITS_PER_BYTE ||
	    (r->nid != NUMA_NO_NODE && (r->nid < 0 || r->nid >= MAX_NUMNODES)))
		return -EINVAL;

	if (base < SZ_4G || !IS_ALIGNED(base | size, BIT_ULL(r->align_shift)) ||
	    !extmem_kho_is_ram(base, size))
		return -EINVAL;
	if (memblock_addrs_overlap(base, size, ser_phys, PAGE_SIZE) ||
	    memblock_is_region_reserved(base, size))
		return -EBUSY;

	for (j = 0; j < idx; j++) {
		if (memblock_addrs_overlap(base, size, ser->regions[j].base,
					   ser->regions[j].size))
			return -EINVAL;
	}

	return 0;
}

/*
 * Runs before kho_memory_init_early() -> kho_discover_noprsrv() so revived
 * extmem ranges are removed from memblock before KHO marks unpreserved RAM as
 * MEMBLOCK_KHO_NOPRSRV.
 */
int __init extmem_kho_revive(void)
{
	const struct kho_extmem_ser *ser;
	phys_addr_t ser_phys;
	size_t blob_size;
	unsigned int i;
	int err;

	err = kho_retrieve_subtree(EXTMEM_KHO_ENTRY_NAME, &ser_phys,
				   &blob_size);
	if (err == -ENOENT)
		return -ENOENT;
	if (err) {
		pr_warn_once("failed to retrieve KHO subtree: %pe\n",
			     ERR_PTR(err));
		return err;
	}

	if (!ser_phys || !PAGE_ALIGNED(ser_phys) || blob_size < sizeof(*ser) ||
	    blob_size > struct_size(ser, regions, EXTMEM_MAX_REGIONS) ||
	    !extmem_kho_is_ram(ser_phys, PAGE_SIZE)) {
		err = -EINVAL;
		goto err_warn;
	}

	ser = phys_to_virt(ser_phys);
	if (ser->version != KHO_EXTMEM_VERSION || !ser->nr_regions ||
	    blob_size != struct_size(ser, regions, ser->nr_regions)) {
		err = -EINVAL;
		goto err_warn;
	}

	extmem_kho_in_ser_phys = ser_phys;

	for (i = 0; i < ser->nr_regions; i++) {
		err = extmem_kho_validate_region(ser, i, ser_phys);
		if (err)
			goto err_warn;

		extmem_regions[i] = (struct extmem_region) {
			.base = ser->regions[i].base,
			.size = ser->regions[i].size,
			.align = BIT_ULL(ser->regions[i].align_shift),
			.nid = ser->regions[i].nid,
		};
	}

	err = extmem_commit_regions(ser->nr_regions, "KHO revived");
	if (err)
		goto err_warn;

	return 0;

err_warn:
	pr_warn_once("invalid KHO subtree: %pe\n", ERR_PTR(err));
	return err;
}

static int __init extmem_kho_init(void)
{
	struct kho_extmem_ser *ser;
	unsigned int i;
	size_t size;
	int err;

	if (extmem_kho_in_ser_phys && is_kho_boot())
		kho_restore_free(phys_to_virt(extmem_kho_in_ser_phys));

	if (!kho_is_enabled() || !extmem_nr_regions)
		return 0;

	size = struct_size(ser, regions, extmem_nr_regions);
	ser = kho_alloc_preserve(size);
	if (IS_ERR(ser)) {
		pr_err("failed to allocate KHO buffer: %pe\n", ser);
		return PTR_ERR(ser);
	}

	ser->version = KHO_EXTMEM_VERSION;
	ser->nr_regions = extmem_nr_regions;
	for (i = 0; i < extmem_nr_regions; i++) {
		ser->regions[i] = (struct kho_extmem_region_ser) {
			.base = extmem_regions[i].base,
			.size = extmem_regions[i].size,
			.nid = extmem_regions[i].nid,
			.align_shift = ilog2(extmem_regions[i].align),
		};
	}

	err = kho_add_subtree(EXTMEM_KHO_ENTRY_NAME, ser, size);
	if (err) {
		pr_err("failed to register KHO subtree: %pe\n", ERR_PTR(err));
		kho_unpreserve_free(ser);
		return err;
	}

	return 0;
}
late_initcall(extmem_kho_init);
