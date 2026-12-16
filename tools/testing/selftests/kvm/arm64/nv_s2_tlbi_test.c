// SPDX-License-Identifier: GPL-2.0-only
/*
 * nv_s2_tlbi_test - Test KVM's emulation of the stage-2 TLBIs by IPA that an
 * L1 hypervisor issues at vEL2.
 *
 * KVM backs the L1's stage-2 with a shadow stage-2, and emulates a stage-2
 * TLBI by unmapping part of the shadow.
 *
 * nv_s2_tlbi: the L1's stage-2 maps one leaf, a page or a level 2 block, to
 * old memory, and the L2 reads the start, middle and end of the leaf.  Then
 * the L1 moves the leaf to new memory (break, the TLBI and a TLBI VMALLE1IS,
 * make) and the L2 reads it again.  This is done for every TLBI by IPA
 * (IPAS2E1, IPAS2LE1, RIPAS2E1 and RIPAS2LE1, in their IS, OS and
 * non-shareable forms, with and without nXS), every TTL hint or range
 * granule, and addresses at the start and middle of the leaf and above the
 * IPA limits.  No TLBI may make the host WARN.  When the architecture
 * requires the TLBI to remove the leaf (no hint or a correct one, and an
 * address inside the leaf), the L2 must see the new memory at all three
 * places.  The variants cover each stage-2 granule the L1 can use and each
 * leaf level, with ordinary memory behind the leaf and with dirty logging,
 * which makes KVM hold a block as many small shadow leaves.
 *
 * nv_s2_tlbi_undef: with FEAT_TLBIOS, FEAT_TLBIRANGE or FEAT_XS hidden from
 * the L1, the TLBIs by IPA that need the feature must UNDEF and the others
 * must not.
 */
#include <stdio.h>
#include <unistd.h>

#include <linux/bitfield.h>
#include <linux/sizes.h>

#include <asm/sysreg.h>

#include "kvm_util.h"
#include "processor.h"
#include "test_util.h"
#include "ucall.h"

#include "kselftest_harness.h"

#define DATA_SLOT		10
#define TEST_IPA		0xc0000000UL	/* the L2's IPA of the leaf */
#define DATA_GPA		0x100000000UL	/* the old memory, then the new */
#define L1_IPA_BITS		32
#define TEST_VMID		1UL

/* The first 8 bytes of each probed page: the tag, plus the offset in the leaf. */
#define OLD_TAG			0x01d0000000000000UL
#define NEW_TAG			0x0e40000000000000UL

/*
 * Stage-2 descriptors: Normal Write-Back memory (MemAttr 0b1111),
 * read/write (S2AP 0b11), Inner Shareable, AF set.
 */
#define S2_ATTRS		((0xfUL << 2) | (3UL << 6) | (3UL << 8) | BIT(10))
#define S2_BLOCK		(S2_ATTRS | BIT(0))
#define S2_PAGE			(S2_ATTRS | BIT(0) | BIT(1))
#define S2_TABLE		(BIT(0) | BIT(1))

/* VTCR_EL2.PS for 40 bits of PA. */
#define VTCR_PS_40		2UL

#define F_OS			BIT(0)	/* needs FEAT_TLBIOS */
#define F_RANGE			BIT(1)	/* needs FEAT_TLBIRANGE */
#define F_XS			BIT(2)	/* needs FEAT_XS */

/* Each TLBI by IPA: name, CRn, CRm, op2 (op1 is 4) and the features it needs. */
#define FOR_EACH_TLBI_IPA(X)						\
	X(IPAS2E1IS,		8, 0, 1, 0)				\
	X(RIPAS2E1IS,		8, 0, 2, F_RANGE)			\
	X(IPAS2LE1IS,		8, 0, 5, 0)				\
	X(RIPAS2LE1IS,		8, 0, 6, F_RANGE)			\
	X(IPAS2E1OS,		8, 4, 0, F_OS)				\
	X(IPAS2E1,		8, 4, 1, 0)				\
	X(RIPAS2E1,		8, 4, 2, F_RANGE)			\
	X(RIPAS2E1OS,		8, 4, 3, F_RANGE | F_OS)		\
	X(IPAS2LE1OS,		8, 4, 4, F_OS)				\
	X(IPAS2LE1,		8, 4, 5, 0)				\
	X(RIPAS2LE1,		8, 4, 6, F_RANGE)			\
	X(RIPAS2LE1OS,		8, 4, 7, F_RANGE | F_OS)		\
	X(IPAS2E1ISNXS,		9, 0, 1, F_XS)				\
	X(RIPAS2E1ISNXS,	9, 0, 2, F_XS | F_RANGE)		\
	X(IPAS2LE1ISNXS,	9, 0, 5, F_XS)				\
	X(RIPAS2LE1ISNXS,	9, 0, 6, F_XS | F_RANGE)		\
	X(IPAS2E1OSNXS,		9, 4, 0, F_XS | F_OS)			\
	X(IPAS2E1NXS,		9, 4, 1, F_XS)				\
	X(RIPAS2E1NXS,		9, 4, 2, F_XS | F_RANGE)		\
	X(RIPAS2E1OSNXS,	9, 4, 3, F_XS | F_RANGE | F_OS)		\
	X(IPAS2LE1OSNXS,	9, 4, 4, F_XS | F_OS)			\
	X(IPAS2LE1NXS,		9, 4, 5, F_XS)				\
	X(RIPAS2LE1NXS,		9, 4, 6, F_XS | F_RANGE)		\
	X(RIPAS2LE1OSNXS,	9, 4, 7, F_XS | F_RANGE | F_OS)

#define TLBI_ENUM(name, crn, crm, op2, flags)	TLBI_##name,
enum tlbi_op {
	FOR_EACH_TLBI_IPA(TLBI_ENUM)
	NR_TLBI_IPA,
	TLBI_NONE = NR_TLBI_IPA,	/* move the leaf without a TLBI */
};

#define TLBI_INFO(name, crn, crm, op2, flags)	[TLBI_##name] = { #name, flags },
static const struct {
	const char *name;
	unsigned int flags;
} tlbi_info[] = {
	FOR_EACH_TLBI_IPA(TLBI_INFO)
	[TLBI_NONE] = { "none", 0 },
};

/* A stage-2 translation granule. */
struct granule {
	unsigned int shift;
	u64 vtcr_tg0;
	u8 tlbi_tg;		/* the TG field of TTL and of a range TLBI */
	int start_level;	/* with a 32-bit IPA space and VTCR_EL2.SL0 1 */
};

static const struct granule granule_4k = { 12, 0, 1, 1 };
static const struct granule granule_16k = { 14, 2, 2, 2 };
static const struct granule granule_64k = { 16, 1, 3, 2 };

static unsigned int level_shift(const struct granule *g, int level)
{
	return g->shift + (3 - level) * (g->shift - 3);
}

#define MAX_CASES		4096
#define NR_PROBES		3
#define HVC_PROBES		1

struct tlbi_case {
	u64 op;
	u64 xt;
};

/* Set up by the host. */
static struct tlbi_case cases[MAX_CASES];
static u64 nr_cases;
static u64 probe_offset[NR_PROBES];
static u64 l2_stack_top;
static u64 test_vtcr;
static u64 test_vttbr;
static u64 *leaf;		/* the L1's stage-2 descriptor of the leaf */
static u64 leaf_old, leaf_new;

/* The L1's state. */
static u64 cur_case;
static bool moved;
static bool tlbi_undef;

#define TLBI_SWITCH_CASE(name, crn, crm, op2, flags)			\
	case TLBI_##name:						\
		asm volatile("sys #4, c" #crn ", c" #crm ", #" #op2 ", %0"	\
			     : : "r"(xt) : "memory");			\
		break;

static void issue_tlbi(u64 op, u64 xt)
{
	dsb(ishst);

	switch (op) {
	FOR_EACH_TLBI_IPA(TLBI_SWITCH_CASE)
	case TLBI_NONE:
		break;
	default:
		GUEST_FAIL("Unknown TLBI op %lu", op);
	}

	dsb(ish);
	isb();
}

/*
 * A TLBI by IPA only has to remove stage-2 entries: cached stage-1+2
 * entries for the L2's VA may stay until a stage-1 invalidation, as in
 * KVM's own __kvm_tlb_flush_vmid_ipa().  KVM emulates this TLBI from vEL2
 * without unmapping anything from the shadow stage-2, so a shadow entry
 * that the TLBI by IPA left behind can still be seen.
 */
static void invalidate_stage1(void)
{
	asm volatile("tlbi vmalle1is" : : : "memory");
	dsb(ish);
	isb();
}

/* A TLBI that KVM refuses UNDEFs at vEL2: note it and skip the TLBI. */
static void l1_undef_handler(struct ex_regs *regs)
{
	tlbi_undef = true;
	regs->pc += 4;
}

static void l2_code(void)
{
	for (;;) {
		u64 v0 = READ_ONCE(*(u64 *)(TEST_IPA + probe_offset[0]));
		u64 v1 = READ_ONCE(*(u64 *)(TEST_IPA + probe_offset[1]));
		u64 v2 = READ_ONCE(*(u64 *)(TEST_IPA + probe_offset[2]));

		register u64 x0 asm("x0") = HVC_PROBES;
		register u64 x1 asm("x1") = v0;
		register u64 x2 asm("x2") = v1;
		register u64 x3 asm("x3") = v2;

		asm volatile("hvc #0"
			     : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
	}
}

static void set_leaf(u64 desc)
{
	WRITE_ONCE(*leaf, desc);
	dsb(ishst);
	isb();
}

/*
 * Each case takes two rounds of the L2's loop: the first must read the old
 * memory, then the L1 moves the leaf with the case's TLBI, and the second
 * read goes to the host.  Then the L1 moves the leaf back with a TLBI of the
 * leaf's IPA with no hint, and the next case's first read checks that it
 * worked.  A TLBI VMALLS12E1IS would also do, but KVM unmaps the whole IPA
 * space for it, which takes minutes under emulation.
 */
static void l1_hvc_handler(struct ex_regs *regs)
{
	struct tlbi_case *c = &cases[cur_case];
	int i;

	GUEST_ASSERT_EQ(regs->regs[0], HVC_PROBES);

	if (!moved) {
		for (i = 0; i < NR_PROBES; i++)
			__GUEST_ASSERT(regs->regs[1 + i] == (OLD_TAG | probe_offset[i]),
				       "case %lu: L2 read 0x%lx at IPA 0x%lx, not the old 0x%lx",
				       cur_case, regs->regs[1 + i],
				       TEST_IPA + probe_offset[i], OLD_TAG | probe_offset[i]);

		set_leaf(0);
		tlbi_undef = false;
		issue_tlbi(c->op, c->xt);
		if (c->op != TLBI_NONE)
			invalidate_stage1();
		set_leaf(leaf_new);
		moved = true;
		return;
	}

	GUEST_SYNC_ARGS(cur_case, tlbi_undef, regs->regs[1], regs->regs[2],
			regs->regs[3]);

	set_leaf(0);
	issue_tlbi(TLBI_IPAS2E1IS, TEST_IPA >> 12);
	invalidate_stage1();
	set_leaf(leaf_old);
	moved = false;

	if (++cur_case == nr_cases)
		GUEST_DONE();
}

/*
 * Enter the L2 at vEL1 on the test's stage-1.  With E2H=1 the _EL1
 * accessors reach the EL2 registers and the _EL12 accessors the real EL1
 * registers.
 */
static void l1_code(void)
{
	GUEST_ASSERT_EQ(get_current_el(), 2);

	write_sysreg_s(read_sysreg(sctlr_el1), SYS_SCTLR_EL12);
	write_sysreg_s(read_sysreg(tcr_el1), SYS_TCR_EL12);
	write_sysreg_s(read_sysreg(ttbr0_el1), SYS_TTBR0_EL12);
	write_sysreg_s(read_sysreg(mair_el1), SYS_MAIR_EL12);
	write_sysreg_s(read_sysreg(cpacr_el1), SYS_CPACR_EL12);
	write_sysreg_s(read_sysreg(vbar_el1), SYS_VBAR_EL12);
	write_sysreg(l2_stack_top, sp_el1);

	write_sysreg(test_vtcr, vtcr_el2);
	write_sysreg(test_vttbr, vttbr_el2);
	isb();
	write_sysreg((read_sysreg(hcr_el2) & ~HCR_EL2_TGE) | HCR_EL2_VM, hcr_el2);
	isb();

	write_sysreg(PSR_MODE_EL1h | PSR_F_BIT | PSR_I_BIT | PSR_A_BIT |
		     PSR_D_BIT, spsr_el2);
	write_sysreg((u64)l2_code, elr_el2);
	asm volatile("eret");

	GUEST_FAIL("eret to L2 returned");
}

/* nv_s2_tlbi_undef: the L1 issues each TLBI once, at vEL2. */
static void l1_undef_code(void)
{
	u64 op;

	for (op = 0; op < NR_TLBI_IPA; op++) {
		tlbi_undef = false;
		issue_tlbi(op, TEST_IPA >> 12);
		GUEST_SYNC_ARGS(op, tlbi_undef, 0, 0, 0);
	}
	GUEST_DONE();
}

static long read_warn_count(void)
{
	FILE *f = fopen("/sys/kernel/warn_count", "r");
	long n = -1;

	if (f) {
		if (fscanf(f, "%ld", &n) != 1)
			n = -1;
		fclose(f);
	}
	return n;
}

static u64 get_id_reg(struct kvm_vcpu *vcpu, u64 id)
{
	return vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(id));
}

static unsigned int l1_features(struct kvm_vcpu *vcpu)
{
	u64 isar0 = get_id_reg(vcpu, SYS_ID_AA64ISAR0_EL1);
	u64 isar1 = get_id_reg(vcpu, SYS_ID_AA64ISAR1_EL1);
	unsigned int f = 0;

	if (FIELD_GET(ID_AA64ISAR0_EL1_TLB_MASK, isar0) >= ID_AA64ISAR0_EL1_TLB_OS)
		f |= F_OS;
	if (FIELD_GET(ID_AA64ISAR0_EL1_TLB_MASK, isar0) >= ID_AA64ISAR0_EL1_TLB_RANGE)
		f |= F_RANGE;
	if (FIELD_GET(ID_AA64ISAR1_EL1_XS_MASK, isar1) >= ID_AA64ISAR1_EL1_XS_IMP)
		f |= F_XS;
	return f;
}

/* The L1's PA range, which is also the largest IPA it can give its L2. */
static unsigned int l1_pa_bits(struct kvm_vcpu *vcpu)
{
	static const unsigned int bits[] = { 32, 36, 40, 42, 44, 48, 52 };
	u64 parange = FIELD_GET(ID_AA64MMFR0_EL1_PARANGE_MASK,
				get_id_reg(vcpu, SYS_ID_AA64MMFR0_EL1));

	return bits[min_t(u64, parange, ARRAY_SIZE(bits) - 1)];
}

static bool l1_has_ttl(struct kvm_vcpu *vcpu)
{
	return FIELD_GET(ID_AA64MMFR2_EL1_TTL_MASK,
			 get_id_reg(vcpu, SYS_ID_AA64MMFR2_EL1)) != 0;
}

/* Can the L1 use this granule at stage-2? */
static bool l1_has_s2_granule(struct kvm_vcpu *vcpu, const struct granule *g)
{
	u64 mmfr0 = get_id_reg(vcpu, SYS_ID_AA64MMFR0_EL1);
	u64 tgran_2, tgran;

	switch (g->shift) {
	case 12:
		tgran_2 = FIELD_GET(ID_AA64MMFR0_EL1_TGRAN4_2_MASK, mmfr0);
		tgran = FIELD_GET(ID_AA64MMFR0_EL1_TGRAN4_MASK, mmfr0);
		if (tgran_2 == ID_AA64MMFR0_EL1_TGRAN4_2_TGRAN4)
			return tgran != ID_AA64MMFR0_EL1_TGRAN4_NI;
		return tgran_2 != ID_AA64MMFR0_EL1_TGRAN4_2_NI;
	case 14:
		tgran_2 = FIELD_GET(ID_AA64MMFR0_EL1_TGRAN16_2_MASK, mmfr0);
		tgran = FIELD_GET(ID_AA64MMFR0_EL1_TGRAN16_MASK, mmfr0);
		if (tgran_2 == ID_AA64MMFR0_EL1_TGRAN16_2_TGRAN16)
			return tgran != ID_AA64MMFR0_EL1_TGRAN16_NI;
		return tgran_2 != ID_AA64MMFR0_EL1_TGRAN16_2_NI;
	default:
		tgran_2 = FIELD_GET(ID_AA64MMFR0_EL1_TGRAN64_2_MASK, mmfr0);
		tgran = FIELD_GET(ID_AA64MMFR0_EL1_TGRAN64_MASK, mmfr0);
		if (tgran_2 == ID_AA64MMFR0_EL1_TGRAN64_2_TGRAN64)
			return tgran != ID_AA64MMFR0_EL1_TGRAN64_NI;
		return tgran_2 != ID_AA64MMFR0_EL1_TGRAN64_2_NI;
	}
}

static struct kvm_vcpu *create_l1(struct kvm_vm **vm, void *guest_code)
{
	struct kvm_vcpu_init init;
	struct kvm_vcpu *vcpu;

	*vm = vm_create(1);
	kvm_get_default_vcpu_target(*vm, &init);
	init.features[0] |= BIT(KVM_ARM_VCPU_HAS_EL2);
	vcpu = aarch64_vcpu_add(*vm, 0, &init, guest_code);
	return vcpu;
}

static void install_handlers(struct kvm_vm *vm, struct kvm_vcpu *vcpu)
{
	vm_init_descriptor_tables(vm);
	vcpu_init_descriptor_tables(vcpu);
	vm_install_sync_handler(vm, VECTOR_SYNC_LOWER_64, ESR_ELx_EC_HVC64,
				l1_hvc_handler);
	vm_install_sync_handler(vm, VECTOR_SYNC_CURRENT, ESR_ELx_EC_UNKNOWN,
				l1_undef_handler);
}

/* A zeroed, granule-aligned stage-2 table in guest memory. */
static u64 *alloc_s2_table(struct kvm_vm *vm, const struct granule *g,
			   gpa_t *gpa, gva_t *gva)
{
	u64 size = 1UL << g->shift;
	gva_t va = vm_alloc(vm, 2 * size, KVM_UTIL_MIN_VADDR);
	gpa_t pa = addr_gva2gpa(vm, va);
	u64 off = ((pa + size - 1) & ~(size - 1)) - pa;
	u64 *table = addr_gpa2hva(vm, pa + off);

	memset(table, 0, size);
	*gpa = pa + off;
	*gva = va + off;
	return table;
}

static unsigned int s2_index(const struct granule *g, int level, u64 ipa)
{
	return (ipa >> level_shift(g, level)) & ((1UL << (g->shift - 3)) - 1);
}

/*
 * The L1's stage-2 maps IPA 0 to TEST_IPA 1:1 with blocks at the start
 * level, for the L2's code, stack and page tables.  It maps TEST_IPA to the
 * old memory with one leaf at leaf_level, and nothing else.
 */
static void build_l1_stage2(struct kvm_vm *vm, const struct granule *g,
			    int leaf_level, gpa_t old_gpa, gpa_t new_gpa)
{
	u64 start_size = 1UL << level_shift(g, g->start_level);
	u64 leaf_type = leaf_level == 3 ? S2_PAGE : S2_BLOCK;
	gpa_t table_gpa, next_gpa;
	gva_t table_gva, next_gva;
	u64 *table, *next;
	int level;
	u64 ipa;

	table = alloc_s2_table(vm, g, &table_gpa, &table_gva);
	test_vttbr = table_gpa | (TEST_VMID << 48);

	for (ipa = 0; ipa < TEST_IPA; ipa += start_size)
		table[s2_index(g, g->start_level, ipa)] = ipa | S2_BLOCK;

	for (level = g->start_level; level < leaf_level; level++) {
		next = alloc_s2_table(vm, g, &next_gpa, &next_gva);
		table[s2_index(g, level, TEST_IPA)] = next_gpa | S2_TABLE;
		table = next;
		table_gva = next_gva;
	}

	leaf_old = old_gpa | leaf_type;
	leaf_new = new_gpa | leaf_type;
	table[s2_index(g, leaf_level, TEST_IPA)] = leaf_old;
	leaf = (u64 *)(table_gva + 8 * s2_index(g, leaf_level, TEST_IPA));

	test_vtcr = (64 - L1_IPA_BITS) | (1UL << 6) | (1UL << 8) | (1UL << 10) |
		    (3UL << 12) | (g->vtcr_tg0 << 14) | (VTCR_PS_40 << 16) | BIT(31);

	sync_global_to_guest(vm, test_vttbr);
	sync_global_to_guest(vm, test_vtcr);
	sync_global_to_guest(vm, leaf);
	sync_global_to_guest(vm, leaf_old);
	sync_global_to_guest(vm, leaf_new);
}

/* What the host knows about each case. */
struct case_info {
	u64 ipa_start, ipa_end;	/* what the TLBI names */
	bool must_remove;	/* the architecture requires the leaf to go */
};

FIXTURE(nv_s2_tlbi) {
	struct kvm_vm *vm;
	struct kvm_vcpu *vcpu;
	struct case_info info[MAX_CASES];
	u64 leaf_size;
};

FIXTURE_VARIANT(nv_s2_tlbi) {
	const struct granule *granule;
	int leaf_level;
	bool dirty_log;
};

static void add_case(FIXTURE_DATA(nv_s2_tlbi) *self, u64 op, u64 xt,
		     u64 ipa_start, u64 ipa_end, bool must_remove)
{
	TEST_ASSERT(nr_cases < MAX_CASES, "more than %d cases", MAX_CASES);
	cases[nr_cases] = (struct tlbi_case){ op, xt };
	self->info[nr_cases] = (struct case_info){ ipa_start, ipa_end, must_remove };
	nr_cases++;
}

/*
 * A range TLBI with a TTL of level 1 or 2 invalidates an UNPREDICTABLE range
 * unless its base is aligned to a block of that level (TLBI RIPAS2E1).
 */
static bool range_base_aligned(const struct granule *g, u64 ttl, u64 start)
{
	if (ttl != 1 && ttl != 2)
		return true;
	return !(start & ((1UL << level_shift(g, ttl)) - 1));
}

static bool hits_leaf(FIXTURE_DATA(nv_s2_tlbi) *self, u64 start, u64 end)
{
	return start < TEST_IPA + self->leaf_size && end > TEST_IPA;
}

/*
 * Every TLBI by IPA the L1 has, with every hint, at the leaf's start and
 * middle, above the IPA size of the L1's stage-2, at the top of the L1's PA
 * range (the largest IPA an L1 can give its L2) and above it.  The range
 * TLBIs also get a range that starts one granule below the L1's PA range and
 * runs far past it.
 */
static u64 range_xt(u64 tg, u64 scale, u64 num, u64 ttl, u64 base)
{
	/*
	 * TG in Xt[47:46], SCALE[45:44], NUM[43:39], TTL[38:37], BaseADDR[36:0]
	 * in units of TG.  The range is (NUM + 1) << (5 * SCALE + 1) granules.
	 */
	return (tg << 46) | (scale << 44) | (num << 39) | (ttl << 37) |
	       (base & GENMASK_ULL(36, 0));
}

/* A TG of 0 is reserved; KVM treats it as 64K, and so does this test. */
static unsigned int range_tg_shift(u64 tg)
{
	return tg == 1 ? 12 : tg == 2 ? 14 : 16;
}

static void add_cases(FIXTURE_DATA(nv_s2_tlbi) *self, const struct granule *g,
		      int leaf_level, unsigned int features, bool has_ttl,
		      unsigned int pa_bits)
{
	/*
	 * A TLBI by IPA carries IPA[47:12]: with a 48-bit PA range, use the
	 * top of it instead of 1 << 48, which would wrap to 0.
	 */
	u64 above_pa = pa_bits < 48 ? BIT_ULL(pa_bits) : BIT_ULL(48) - SZ_64K;
	u64 ipas[] = { TEST_IPA, TEST_IPA + self->leaf_size / 2,
		       BIT_ULL(L1_IPA_BITS), BIT_ULL(pa_bits - 1), above_pa };
	u8 good_ttl = (g->tlbi_tg << 2) | leaf_level;
	u64 op, ttl, tg, i;

	/* The old leaf must stay without a TLBI, or no stale entry can be seen. */
	add_case(self, TLBI_NONE, 0, 0, 0, false);

	for (op = 0; op < NR_TLBI_IPA; op++) {
		if (tlbi_info[op].flags & ~features)
			continue;

		for (i = 0; i < ARRAY_SIZE(ipas); i++) {
			u64 ipa = ipas[i];

			if (i == 1 && self->leaf_size / 2 < SZ_4K)
				continue;

			if (!(tlbi_info[op].flags & F_RANGE)) {
				/* IPA[47:12] in Xt[35:0], TTL in Xt[47:44]. */
				for (ttl = 0; ttl < 16; ttl++) {
					if (ttl && !has_ttl)
						continue;
					add_case(self, op, (ipa >> 12) | (ttl << 44),
						 ipa, ipa + 1,
						 hits_leaf(self, ipa, ipa + 1) &&
						 (!ttl || ttl == good_ttl));
				}
				continue;
			}

			for (tg = 0; tg < 4; tg++) {
				unsigned int shift = range_tg_shift(tg);
				/* 2 granules from the IPA, 64 from one below it */
				static const struct { u64 below, num; } shapes[] = {
					{ 0, 0 }, { 1, 31 },
				};
				int s;

				for (s = 0; s < ARRAY_SIZE(shapes); s++) {
					u64 base = (ipa >> shift) - shapes[s].below;
					u64 start = base << shift;
					u64 end = start + (((shapes[s].num + 1) * 2) << shift);

					if (shapes[s].below > (ipa >> shift))
						continue;

					for (ttl = 0; ttl < 4; ttl++)
						add_case(self, op,
							 range_xt(tg, 0, shapes[s].num, ttl, base),
							 start, end,
							 tg == g->tlbi_tg &&
							 hits_leaf(self, start, end) &&
							 (!ttl || ttl == leaf_level) &&
							 range_base_aligned(g, ttl, start));
				}
			}
		}

		if (!(tlbi_info[op].flags & F_RANGE))
			continue;

		/* 2M granules from one granule below the L1's PA range. */
		for (tg = 0; tg < 4; tg++) {
			unsigned int shift = range_tg_shift(tg);
			u64 base = (BIT_ULL(pa_bits) >> shift) - 1;

			for (ttl = 0; ttl < 4; ttl++)
				add_case(self, op, range_xt(tg, 3, 31, ttl, base),
					 base << shift, BIT_ULL(pa_bits), false);
		}
	}
}

FIXTURE_SETUP(nv_s2_tlbi)
{
	const struct granule *g = variant->granule;
	struct kvm_vm *vm;
	gpa_t old_gpa, new_gpa;
	gva_t stack;
	int i;

	if (!test_supports_el2())
		SKIP(return, "no nested virtualization (boot with kvm-arm.mode=nested)");
	if (read_warn_count() < 0)
		SKIP(return, "no /sys/kernel/warn_count");

	self->vcpu = create_l1(&self->vm, l1_code);
	vm = self->vm;

	if (!l1_has_s2_granule(self->vcpu, g))
		SKIP(return, "the L1 can't use a %luK stage-2 granule",
		     (1UL << g->shift) / SZ_1K);
	if (FIELD_GET(ID_AA64MMFR0_EL1_PARANGE_MASK,
		      get_id_reg(self->vcpu, SYS_ID_AA64MMFR0_EL1)) < VTCR_PS_40)
		SKIP(return, "the L1's PA range is smaller than 40 bits");

	kvm_arch_vm_finalize_vcpus(vm);
	install_handlers(vm, self->vcpu);

	stack = vm_alloc(vm, 4 * vm->page_size, KVM_UTIL_MIN_VADDR);
	l2_stack_top = stack + 4 * vm->page_size;
	sync_global_to_guest(vm, l2_stack_top);

	/* The old memory and then the new, each the size of the leaf. */
	self->leaf_size = 1UL << level_shift(g, variant->leaf_level);
	if (self->leaf_size < vm->page_size)
		SKIP(return, "the leaf is smaller than the test's stage-1 pages");
	old_gpa = DATA_GPA;
	new_gpa = DATA_GPA + self->leaf_size;
	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS, DATA_GPA, DATA_SLOT,
				    2 * self->leaf_size / vm->page_size,
				    variant->dirty_log ? KVM_MEM_LOG_DIRTY_PAGES : 0);

	/* Probe the start, middle and last page of the leaf. */
	probe_offset[0] = 0;
	probe_offset[1] = self->leaf_size / 2 & ~(vm->page_size - 1);
	probe_offset[2] = self->leaf_size - vm->page_size;
	for (i = 0; i < NR_PROBES; i++) {
		*(u64 *)addr_gpa2hva(vm, old_gpa + probe_offset[i]) = OLD_TAG | probe_offset[i];
		*(u64 *)addr_gpa2hva(vm, new_gpa + probe_offset[i]) = NEW_TAG | probe_offset[i];
		if (!i || probe_offset[i] != probe_offset[i - 1])
			virt_map(vm, TEST_IPA + probe_offset[i],
				 TEST_IPA + probe_offset[i], 1);
	}
	sync_global_to_guest(vm, probe_offset);

	build_l1_stage2(vm, g, variant->leaf_level, old_gpa, new_gpa);

	nr_cases = 0;
	add_cases(self, g, variant->leaf_level, l1_features(self->vcpu),
		  l1_has_ttl(self->vcpu), min(l1_pa_bits(self->vcpu), 48U));
	sync_global_to_guest(vm, cases);
	sync_global_to_guest(vm, nr_cases);
}

FIXTURE_TEARDOWN(nv_s2_tlbi)
{
	if (self->vm)
		kvm_vm_free(self->vm);
}

/* Each granule and leaf level, with ordinary memory and with dirty logging. */
#define S2_TLBI_VARIANTS(gran, level)					\
FIXTURE_VARIANT_ADD(nv_s2_tlbi, gran##_level##level) {			\
	.granule = &granule_##gran,					\
	.leaf_level = level,						\
};									\
FIXTURE_VARIANT_ADD(nv_s2_tlbi, gran##_level##level##_dirty_log) {	\
	.granule = &granule_##gran,					\
	.leaf_level = level,						\
	.dirty_log = true,						\
}

S2_TLBI_VARIANTS(4k, 3);
S2_TLBI_VARIANTS(4k, 2);
S2_TLBI_VARIANTS(16k, 3);
S2_TLBI_VARIANTS(16k, 2);
S2_TLBI_VARIANTS(64k, 3);
S2_TLBI_VARIANTS(64k, 2);

#define MAX_REPORTED		32

TEST_F_TIMEOUT(nv_s2_tlbi, tlbi_removes_the_leaf, 1800)
{
	unsigned int failures = 0;
	long warns = read_warn_count();
	struct ucall uc;
	u64 n = 0;

	for (;;) {
		struct case_info *info;
		struct tlbi_case *c;
		const char *why = NULL;
		bool all_new = true;
		long now;
		int i;

		vcpu_run(self->vcpu);
		switch (get_ucall(self->vcpu, &uc)) {
		case UCALL_SYNC:
			break;
		case UCALL_DONE:
			goto done;
		case UCALL_ABORT:
			REPORT_GUEST_ASSERT(uc);
			return;
		default:
			TEST_FAIL("Unexpected ucall %lu", uc.cmd);
		}

		n = uc.args[1];
		c = &cases[n];
		info = &self->info[n];

		for (i = 0; i < NR_PROBES; i++) {
			u64 v = uc.args[3 + i];

			if (v == (NEW_TAG | probe_offset[i]))
				continue;
			all_new = false;
			if (v != (OLD_TAG | probe_offset[i]))
				why = "the L2 read memory that is neither the old nor the new";
		}

		now = read_warn_count();
		if (now != warns)
			why = "the host WARNed: see its kernel log";
		else if (uc.args[2])
			why = "the TLBI UNDEFed, though the L1 has the features it needs";
		else if (!why && info->must_remove && !all_new)
			why = "the L2 still reads the old memory";
		warns = now;

		if (c->op == TLBI_NONE && all_new)
			TH_LOG("the L2 saw the move without a TLBI, so a missed invalidation can't be seen");

		if (!why)
			continue;
		if (failures++ < MAX_REPORTED)
			TH_LOG("case %lu, %s Xt 0x%lx, IPA 0x%lx-0x%lx: %s; read 0x%lx 0x%lx 0x%lx",
			       n, tlbi_info[c->op].name, c->xt, info->ipa_start,
			       info->ipa_end, why, uc.args[3], uc.args[4], uc.args[5]);
	}
done:
	TH_LOG("%lu cases, %u failed", nr_cases, failures);
	EXPECT_EQ(failures, 0);
}

FIXTURE(nv_s2_tlbi_undef) {
	struct kvm_vm *vm;
	struct kvm_vcpu *vcpu;
	unsigned int features;
};

FIXTURE_VARIANT(nv_s2_tlbi_undef) {
	unsigned int hide;
};

FIXTURE_VARIANT_ADD(nv_s2_tlbi_undef, nothing_hidden) {
	.hide = 0,
};

FIXTURE_VARIANT_ADD(nv_s2_tlbi_undef, no_tlbios) {
	.hide = F_OS | F_RANGE,		/* FEAT_TLBIRANGE needs FEAT_TLBIOS */
};

FIXTURE_VARIANT_ADD(nv_s2_tlbi_undef, no_tlbirange) {
	.hide = F_RANGE,
};

FIXTURE_VARIANT_ADD(nv_s2_tlbi_undef, no_xs) {
	.hide = F_XS,
};

FIXTURE_SETUP(nv_s2_tlbi_undef)
{
	u64 isar0, isar1, id;

	if (!test_supports_el2())
		SKIP(return, "no nested virtualization (boot with kvm-arm.mode=nested)");

	self->vcpu = create_l1(&self->vm, l1_undef_code);
	self->features = l1_features(self->vcpu);
	if (variant->hide & ~self->features)
		SKIP(return, "the L1 doesn't have the feature to hide");

	id = KVM_ARM64_SYS_REG(SYS_ID_AA64ISAR0_EL1);
	isar0 = vcpu_get_reg(self->vcpu, id);
	if (variant->hide & F_OS) {
		isar0 &= ~ID_AA64ISAR0_EL1_TLB_MASK;
	} else if (variant->hide & F_RANGE) {
		isar0 &= ~ID_AA64ISAR0_EL1_TLB_MASK;
		isar0 |= FIELD_PREP(ID_AA64ISAR0_EL1_TLB_MASK, ID_AA64ISAR0_EL1_TLB_OS);
	}
	if (__vcpu_set_reg(self->vcpu, id, isar0))
		SKIP(return, "KVM can't hide FEAT_TLBIOS or FEAT_TLBIRANGE");

	id = KVM_ARM64_SYS_REG(SYS_ID_AA64ISAR1_EL1);
	isar1 = vcpu_get_reg(self->vcpu, id);
	if (variant->hide & F_XS)
		isar1 &= ~ID_AA64ISAR1_EL1_XS_MASK;
	if (__vcpu_set_reg(self->vcpu, id, isar1))
		SKIP(return, "KVM can't hide FEAT_XS");

	self->features &= ~variant->hide;
	TEST_ASSERT_EQ(l1_features(self->vcpu), self->features);

	kvm_arch_vm_finalize_vcpus(self->vm);
	install_handlers(self->vm, self->vcpu);
}

FIXTURE_TEARDOWN(nv_s2_tlbi_undef)
{
	if (self->vm)
		kvm_vm_free(self->vm);
}

TEST_F(nv_s2_tlbi_undef, undef_without_the_feature)
{
	unsigned int failures = 0;
	struct ucall uc;

	for (;;) {
		bool want, got;
		u64 op;

		vcpu_run(self->vcpu);
		switch (get_ucall(self->vcpu, &uc)) {
		case UCALL_SYNC:
			break;
		case UCALL_DONE:
			EXPECT_EQ(failures, 0);
			return;
		case UCALL_ABORT:
			REPORT_GUEST_ASSERT(uc);
			return;
		default:
			TEST_FAIL("Unexpected ucall %lu", uc.cmd);
		}

		op = uc.args[1];
		got = uc.args[2];
		want = tlbi_info[op].flags & ~self->features;
		if (got != want) {
			failures++;
			TH_LOG("TLBI %s %s, but the L1 %s the features it needs",
			       tlbi_info[op].name, got ? "UNDEFed" : "didn't UNDEF",
			       want ? "doesn't have" : "has");
		}
	}
}

TEST_HARNESS_MAIN
