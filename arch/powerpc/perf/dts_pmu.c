// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Device-tree described PMU driver for Power processors.
 * Copyright 2026 Shivani Nittor, IBM Corporation.
 */

#define pr_fmt(fmt) "pmu_dts: " fmt

#include <linux/bitmap.h>
#include <linux/module.h>
#include <linux/perf_event.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <asm/cputable.h>
#include <asm/perf_regs.h>
#include <asm/reg.h>
#include "dts_pmu.h"
#include "internal.h"
#include "isa207-common.h"

extern u64 PERF_REG_EXTENDED_MASK;

static u32 pmu_dts_nr_pmc;
static char pmu_dts_name[32] = "cpu_dts";

struct dts_field_map dts_field_maps[MAX_FIELDS];
int dts_field_count;

static u32 mmcr_regs_sprs[MAX_MMCR];
static int mmcr_count;

struct pmu_dts_event {
	struct device_attribute attr;
	char name[32];
	char config[32];
};

static struct pmu_dts_event *dts_events[MAX_DTS_EVENTS];
static struct attribute *pmu_dts_events_attrs[MAX_DTS_EVENTS + 1];
static int dts_event_count;

#ifndef C
#define C(x)	PERF_COUNT_HW_CACHE_##x
#endif

static int dts_generic[PERF_COUNT_HW_MAX];
static u64 dts_cache[C(MAX)][C(OP_MAX)][C(RESULT_MAX)];

static const struct { const char *name; int id; } dts_hw_map[] = {
	{ "cpu-cycles",              PERF_COUNT_HW_CPU_CYCLES },
	{ "instructions",            PERF_COUNT_HW_INSTRUCTIONS },
	{ "cache-references",        PERF_COUNT_HW_CACHE_REFERENCES },
	{ "cache-misses",            PERF_COUNT_HW_CACHE_MISSES },
	{ "branch-instructions",     PERF_COUNT_HW_BRANCH_INSTRUCTIONS },
	{ "branch-misses",           PERF_COUNT_HW_BRANCH_MISSES },
	{ "stalled-cycles-frontend", PERF_COUNT_HW_STALLED_CYCLES_FRONTEND },
	{ "stalled-cycles-backend",  PERF_COUNT_HW_STALLED_CYCLES_BACKEND },
};

static const struct { const char *name; int cache, op, res; } dts_cache_map[] = {
#define M(n, c, o, r) { n, C(c), C(OP_##o), C(RESULT_##r) }
	M("L1-dcache-loads",        L1D,  READ,     ACCESS),
	M("L1-dcache-load-misses",  L1D,  READ,     MISS),
	M("L1-dcache-store-misses", L1D,  WRITE,    MISS),
	M("L1-dcache-prefetches",   L1D,  PREFETCH, ACCESS),
	M("L1-icache-loads",        L1I,  READ,     ACCESS),
	M("L1-icache-load-misses",  L1I,  READ,     MISS),
	M("L1-icache-prefetches",   L1I,  PREFETCH, ACCESS),
	M("LLC-loads",              LL,   READ,     ACCESS),
	M("LLC-load-misses",        LL,   READ,     MISS),
	M("LLC-stores",             LL,   WRITE,    ACCESS),
	M("LLC-store-misses",       LL,   WRITE,    MISS),
	M("LLC-prefetches",         LL,   PREFETCH, ACCESS),
	M("branch-loads",           BPU,  READ,     ACCESS),
	M("branch-load-misses",     BPU,  READ,     MISS),
	M("dTLB-load-misses",       DTLB, READ,     MISS),
	M("iTLB-load-misses",       ITLB, READ,     MISS),
#undef M
};

static void dts_map_event(const char *name, u64 code)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(dts_hw_map); i++)
		if (!strcmp(name, dts_hw_map[i].name) && code <= INT_MAX)
			dts_generic[dts_hw_map[i].id] = code;

	for (i = 0; i < ARRAY_SIZE(dts_cache_map); i++)
		if (!strcmp(name, dts_cache_map[i].name))
			dts_cache[dts_cache_map[i].cache]
				 [dts_cache_map[i].op]
				 [dts_cache_map[i].res] = code;
}

static void pmu_dts_free_events(void)
{
	int i;

	for (i = 0; i < dts_event_count; i++) {
		kfree(dts_events[i]);
		dts_events[i] = NULL;
		pmu_dts_events_attrs[i] = NULL;
	}
	dts_event_count = 0;
	pmu_dts_events_attrs[0] = NULL;
}

static ssize_t pmu_dts_event_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct pmu_dts_event *evt =
		container_of(attr, struct pmu_dts_event, attr);

	return sysfs_emit(buf, "%s\n", evt->config);
}

PMU_FORMAT_ATTR(event, "config:0-59");
PMU_FORMAT_ATTR(thresh_cmp, "config1:0-17");

static struct attribute *pmu_dts_format_attrs[] = {
	&format_attr_event.attr,
	&format_attr_thresh_cmp.attr,
	NULL,
};

static struct attribute_group pmu_dts_format_group = {
	.name = "format",
	.attrs = pmu_dts_format_attrs,
};

static ssize_t nr_pmc_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", pmu_dts_nr_pmc);
}

static DEVICE_ATTR_RO(nr_pmc);

static struct attribute *pmu_dts_dt_attrs[] = {
	&dev_attr_nr_pmc.attr,
	NULL,
};

static struct attribute_group pmu_dts_dt_group = {
	.name = "dt",
	.attrs = pmu_dts_dt_attrs,
};

static struct attribute_group pmu_dts_events_group = {
	.name = "events",
	.attrs = pmu_dts_events_attrs,
};

static const struct attribute_group *pmu_dts_attr_groups[] = {
	&pmu_dts_events_group,
	&pmu_dts_format_group,
	&pmu_dts_dt_group,
	NULL,
};

static int dts_compute_mmcr(u64 event[], int n_ev, unsigned int hwc[],
			    struct mmcr_regs *mmcr,
			    struct perf_event *pevents[], u32 flags)
{
	int ret;

	ret = isa207_compute_mmcr_dts(event, n_ev, hwc, mmcr, pevents, flags);
	if (!ret)
		mmcr->mmcr0 |= MMCR0_C56RUN;

	return ret;
}

static struct power_pmu dts_pmu = {
	.name                   = pmu_dts_name,
	.n_counter              = MAX_PMU_COUNTERS,
	.add_fields             = ISA207_ADD_FIELDS,
	.test_adder             = ISA207_TEST_ADDER,
	.group_constraint_mask  = CNST_CACHE_PMC4_MASK,
	.group_constraint_val   = CNST_CACHE_PMC4_VAL,
	.compute_mmcr           = dts_compute_mmcr,
	.get_constraint         = isa207_get_constraint,
	.get_mem_data_src       = isa207_get_mem_data_src,
	.get_mem_weight         = isa207_get_mem_weight,
	.disable_pmc            = isa207_disable_pmc,
	.flags                  = PPMU_HAS_SIER | PPMU_ARCH_207S |
				  PPMU_ARCH_31 | PPMU_HAS_ATTR_CONFIG1 |
				  PPMU_P10,
	.attr_groups            = pmu_dts_attr_groups,
	.capabilities           = PERF_PMU_CAP_EXTENDED_REGS,
};

static int parse_counters(struct device_node *pmu_np)
{
	struct device_node *ctrs_np, *pmc_np;
	unsigned long seen = 0;
	u32 count = 0;

	ctrs_np = of_get_child_by_name(pmu_np, "counters");
	if (!ctrs_np) {
		pr_err("no counters node\n");
		return -EINVAL;
	}

	for_each_child_of_node(ctrs_np, pmc_np) {
		u32 id;

		if (strncmp(pmc_np->name, "pmc", 3) ||
		    kstrtou32(pmc_np->name + 3, 10, &id))
			continue;

		if (!id || id > MAX_PMU_COUNTERS) {
			pr_warn("%s: pmc number out of range, ignored\n",
				pmc_np->name);
			continue;
		}

		if (seen & BIT(id)) {
			pr_err("%s: duplicate pmc node\n", pmc_np->name);
			of_node_put(pmc_np);
			of_node_put(ctrs_np);
			return -EINVAL;
		}

		seen |= BIT(id);
		count++;
	}
	of_node_put(ctrs_np);

	/* The counter index is pmc - 1, so pmc1..pmcN must all be present */
	if (!count || seen != GENMASK(count, 1)) {
		pr_err("counters must be pmc1..pmcN without gaps (found %u)\n",
		       count);
		return -EINVAL;
	}

	dts_pmu.n_counter = count;
	return 0;
}

static int parse_ctrl_regs(struct device_node *pmu_np)
{
	struct device_node *ctrl_np, *reg_np;
	DECLARE_BITMAP(seen, MAX_MMCR);
	u32 id, sprn;

	ctrl_np = of_get_child_by_name(pmu_np, "ctrl-regs");
	if (!ctrl_np) {
		pr_err("no ctrl-regs node\n");
		return -EINVAL;
	}

	memset(mmcr_regs_sprs, 0, sizeof(mmcr_regs_sprs));
	bitmap_zero(seen, MAX_MMCR);
	mmcr_count = 0;

	for_each_child_of_node(ctrl_np, reg_np) {
		if (of_property_read_u32(reg_np, "reg", &id) ||
		    of_property_read_u32(reg_np, "base-reg", &sprn))
			continue;

		if (id >= MAX_MMCR) {
			pr_warn("%s: reg %u out of range, ignored\n",
				reg_np->name, id);
			continue;
		}

		if (!sprn) {
			pr_warn("%s: invalid base-reg 0, ignored\n",
				reg_np->name);
			continue;
		}

		if (test_and_set_bit(id, seen))
			pr_warn("%s: reg %u redefined, using the latest\n",
				reg_np->name, id);
		else
			mmcr_count++;

		mmcr_regs_sprs[id] = sprn;
	}

	of_node_put(ctrl_np);

	if (!mmcr_count) {
		pr_err("no control registers found\n");
		return -EINVAL;
	}

	return 0;
}

static int parse_event_code_format(struct device_node *pmu_np)
{
	struct device_node *fmt_np, *field_np;
	bool seen_pmc = false;
	int nr_prog = 0;

	fmt_np = of_get_child_by_name(pmu_np, "event-code-format");
	if (!fmt_np) {
		pr_err("no event-code-format node\n");
		return -EINVAL;
	}

	dts_field_count = 0;
	for_each_child_of_node(fmt_np, field_np) {
		struct dts_field_map *f;
		bool has_base, has_pgm;
		u32 bits[2], pgm[2];
		int width;

		if (dts_field_count >= MAX_FIELDS) {
			pr_warn("too many event-code-format fields, ignoring the rest\n");
			of_node_put(field_np);
			break;
		}

		f = &dts_field_maps[dts_field_count];
		memset(f, 0, sizeof(*f));
		strscpy(f->name, field_np->name, sizeof(f->name));
		f->is_pmc = !strcmp(field_np->name, "PMCx");

		if (of_property_read_u32_array(field_np, "bits", bits, 2) ||
		    of_property_read_u32(field_np, "ibm,mmcr", &f->mmcr)) {
			pr_warn("%s: missing bits/ibm,mmcr, skipped\n", f->name);
			continue;
		}

		if (bits[0] > bits[1] || bits[1] > 63 || f->mmcr >= MAX_MMCR) {
			pr_warn("%s: invalid bits/ibm,mmcr, skipped\n", f->name);
			continue;
		}

		f->bits_start = bits[0];
		f->bits_end = bits[1];
		width = bits[1] - bits[0] + 1;

		/*
		 * The PMC number is taken from the built-in EVENT_PMC_SHIFT/
		 * EVENT_PMC_MASK layout, so the PMCx field is only checked
		 * against it.
		 */
		if (f->is_pmc) {
			if (f->bits_start != EVENT_PMC_SHIFT ||
			    width != hweight64((u64)EVENT_PMC_MASK))
				pr_warn("PMCx bits differ from the built-in layout, which is used\n");
			seen_pmc = true;
			dts_field_count++;
			continue;
		}

		/* MMCR0 is built from the counters in use, never from a field */
		if (!f->mmcr) {
			pr_warn("%s: fields cannot target MMCR0, skipped\n",
				f->name);
			continue;
		}

		if (!mmcr_regs_sprs[f->mmcr])
			pr_warn("%s: MMCR%u is not described in ctrl-regs\n",
				f->name, f->mmcr);

		has_base = !of_property_read_u32(field_np, "ibm,target-field-base",
						 &f->target_field_base);
		has_pgm = !of_property_read_u32_array(field_np, "ibm,target-fields",
						      pgm, 2);

		if (f->mmcr != 4 && has_base) {
			s64 lo, hi;

			/* per-PMC field: shift = base - pmc * shift */
			if (of_property_read_u32(field_np, "ibm,target-field-shift",
						 &f->target_field_shift)) {
				pr_warn("%s: missing ibm,target-field-shift, skipped\n",
					f->name);
				continue;
			}

			/* Only PMC1 to PMC4 are programmed through the event code */
			hi = (s64)f->target_field_base - f->target_field_shift;
			lo = (s64)f->target_field_base -
			     4 * (s64)f->target_field_shift;
			if (lo < 0 || hi + width > 64) {
				pr_warn("%s: target position out of range, skipped\n",
					f->name);
				continue;
			}

			f->use_target_field_shift = true;
		} else if (has_pgm) {
			if (has_base)
				pr_warn("%s: ibm,target-field-base ignored for MMCR%u\n",
					f->name, f->mmcr);

			if (pgm[0] > 63 || pgm[0] + width > 64) {
				pr_warn("%s: target position out of range, skipped\n",
					f->name);
				continue;
			}

			f->pgm_start = pgm[0];
		} else if (has_base) {
			pr_warn("%s: no target position, skipped\n", f->name);
			continue;
		}

		nr_prog++;
		dts_field_count++;
	}

	of_node_put(fmt_np);

	if (!nr_prog) {
		pr_err("no valid event-code-format fields\n");
		return -EINVAL;
	}

	if (!seen_pmc)
		pr_warn("no PMCx field, using the built-in PMC layout\n");

	return 0;
}

static int parse_events(struct device_node *pmu_np)
{
	struct device_node *events_np, *child;

	events_np = of_get_child_by_name(pmu_np, "events");
	if (!events_np) {
		pr_err("no events node found\n");
		return -EINVAL;
	}

	dts_event_count = 0;
	for_each_child_of_node(events_np, child) {
		struct pmu_dts_event *evt;
		u32 code32[2];
		u64 code;
		int cells, i;

		if (!of_device_is_available(child))
			continue;

		cells = of_property_count_u32_elems(child, "event-code");
		if (cells != 1 && cells != 2) {
			pr_warn("invalid event-code for %s\n", child->name);
			continue;
		}

		if (of_property_read_u32_array(child, "event-code",
					       code32, cells))
			continue;

		code = (cells == 2) ? ((u64)code32[0] << 32) | code32[1]
				    : code32[0];

		if (code >> 60) {
			pr_warn("%s: event-code 0x%llx exceeds config:0-59, skipped\n",
				child->name, code);
			continue;
		}

		if (dts_event_count >= MAX_DTS_EVENTS) {
			pr_warn("too many events, ignoring the rest\n");
			of_node_put(child);
			break;
		}

		if (strlen(child->name) >=
		    sizeof_field(struct pmu_dts_event, name)) {
			pr_warn("%s: event name too long, skipped\n",
				child->name);
			continue;
		}

		for (i = 0; i < dts_event_count; i++)
			if (!strcmp(dts_events[i]->name, child->name))
				break;
		if (i < dts_event_count) {
			pr_warn("%s: duplicate event name, skipped\n",
				child->name);
			continue;
		}

		evt = kzalloc(sizeof(*evt), GFP_KERNEL);
		if (!evt)
			continue;

		strscpy(evt->name, child->name, sizeof(evt->name));
		snprintf(evt->config, sizeof(evt->config),
			 "event=0x%llx", code);

		sysfs_attr_init(&evt->attr.attr);
		evt->attr.attr.name = evt->name;
		evt->attr.attr.mode = 0444;
		evt->attr.show = pmu_dts_event_show;

		dts_events[dts_event_count] = evt;
		pmu_dts_events_attrs[dts_event_count] = &evt->attr.attr;
		dts_event_count++;
		dts_map_event(evt->name, code);
	}

	pmu_dts_events_attrs[dts_event_count] = NULL;
	of_node_put(events_np);

	if (!dts_event_count) {
		pr_err("no valid events\n");
		return -EINVAL;
	}

	return 0;
}

static int pmu_dts_setup(struct device_node *np)
{
	const char *str;
	int ret;

	if (of_property_read_u32(np, "ibm,nr-pmc", &pmu_dts_nr_pmc)) {
		pr_err("ibm,nr-pmc not found in %pOF\n", np);
		return -EINVAL;
	}

	/*
	 * register_power_pmu() always registers the PMU with perf as "cpu";
	 * pmu-name is only used to identify this PMU in the kernel log.
	 */
	if (!of_property_read_string(np, "pmu-name", &str))
		strscpy(pmu_dts_name, str, sizeof(pmu_dts_name));

	ret = parse_counters(np);
	if (ret)
		return ret;

	if (pmu_dts_nr_pmc != dts_pmu.n_counter) {
		pr_warn("ibm,nr-pmc %u != number of pmcN nodes %u, using the latter\n",
			pmu_dts_nr_pmc, dts_pmu.n_counter);
		pmu_dts_nr_pmc = dts_pmu.n_counter;
	}

	ret = parse_ctrl_regs(np);
	if (ret)
		return ret;

	ret = parse_event_code_format(np);
	if (ret)
		return ret;

	return parse_events(np);
}

/* MMCRA IFM bits, the same on POWER9 and POWER10 */
#define DTS_MMCRA_IFM1		0x0000000040000000UL
#define DTS_MMCRA_IFM2		0x0000000080000000UL
#define DTS_MMCRA_IFM3		0x00000000C0000000UL
#define DTS_MMCRA_BHRB_MASK	0x00000000C0000000UL

static u64 dts_bhrb_filter_map(u64 branch_sample_type)
{
	bool isa31 = cpu_has_feature(CPU_FTR_ARCH_31);

	/* No branch filter requested */
	if (branch_sample_type & PERF_SAMPLE_BRANCH_ANY)
		return 0;

	if (branch_sample_type & PERF_SAMPLE_BRANCH_ANY_RETURN)
		return -1;

	/* Indirect call filtering needs ISA 3.1 */
	if (branch_sample_type & PERF_SAMPLE_BRANCH_IND_CALL)
		return isa31 ? DTS_MMCRA_IFM2 : -1;

	/* So does conditional branch filtering */
	if (isa31 && (branch_sample_type & PERF_SAMPLE_BRANCH_COND))
		return DTS_MMCRA_IFM3;

	if (branch_sample_type & PERF_SAMPLE_BRANCH_CALL)
		return -1;

	if (branch_sample_type & PERF_SAMPLE_BRANCH_ANY_CALL)
		return DTS_MMCRA_IFM1;

	return -1;
}

static void dts_config_bhrb(u64 pmu_bhrb_filter)
{
	pmu_bhrb_filter &= DTS_MMCRA_BHRB_MASK;
	mtspr(SPRN_MMCRA, mfspr(SPRN_MMCRA) | pmu_bhrb_filter);
}

/*
 * Called from init_ppc64_pmu() before the built-in PMU drivers. A non-zero
 * return leaves ppmu unset so that the caller falls back to them.
 */
int __init init_dts_pmu(void)
{
	struct device_node *np, *child;
	int ret;

	np = of_find_node_by_path("/pmus/pmu");
	if (!np) {
		pr_debug("no /pmus/pmu node\n");
		return -ENODEV;
	}

	if (!of_device_is_compatible(np, "ibm,power-pmu") ||
	    !cpu_has_feature(CPU_FTR_ARCH_300)) {
		of_node_put(np);
		return -ENODEV;
	}

	dts_pmu.bhrb_filter_map = dts_bhrb_filter_map;
	dts_pmu.config_bhrb = dts_config_bhrb;
	dts_pmu.bhrb_nr = 32;

	/* POWER9: no ISA 3.1 registers and no config1 */
	if (!cpu_has_feature(CPU_FTR_ARCH_31)) {
		dts_pmu.flags &= ~(PPMU_ARCH_31 | PPMU_P10 |
				   PPMU_HAS_ATTR_CONFIG1);
		pmu_dts_format_attrs[1] = NULL;
	}

	if (!of_property_present(np, "ibm,nr-pmc")) {
		for_each_child_of_node(np, child) {
			if (of_property_present(child, "ibm,nr-pmc")) {
				of_node_put(np);
				np = child;
				break;
			}
		}
	}

	ret = pmu_dts_setup(np);
	of_node_put(np);
	if (ret) {
		pmu_dts_free_events();
		return ret;
	}

	dts_pmu.n_generic      = ARRAY_SIZE(dts_generic);
	dts_pmu.generic_events = dts_generic;
	dts_pmu.cache_events   = &dts_cache;

	ret = register_power_pmu(&dts_pmu);
	if (ret) {
		pmu_dts_free_events();
		return ret;
	}

	PERF_REG_EXTENDED_MASK = cpu_has_feature(CPU_FTR_ARCH_31) ?
		PERF_REG_PMU_MASK_31 : PERF_REG_PMU_MASK_300;

	return 0;
}
