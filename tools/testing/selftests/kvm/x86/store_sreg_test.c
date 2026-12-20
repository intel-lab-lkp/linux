// SPDX-License-Identifier: GPL-2.0-only
/*
 * Verify that KVM's emulator writes what the CPU writes for MOV from a segment
 * register, SLDT and STR, with every operand size and with both register and
 * memory destinations, and that it doesn't access memory beyond the 16-bit
 * memory operand.
 */
#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"

/* ModRM 0x00 and 0x08 encode (%rax), 0xc0 and 0xc8 encode %rax/%eax/%ax. */
#define MOV_ES_MEM	".byte 0x8c, 0x00"
#define MOV_ES_REG	".byte 0x8c, 0xc0"
#define SLDT_MEM	".byte 0x0f, 0x00, 0x00"
#define SLDT_REG	".byte 0x0f, 0x00, 0xc0"
#define STR_MEM		".byte 0x0f, 0x00, 0x08"
#define STR_REG		".byte 0x0f, 0x00, 0xc8"

#define OSZ16		".byte 0x66\n\t"
#define OSZ32		""
#define OSZ64		".byte 0x48\n\t"

/* A memory destination only ever gets the 16-bit selector. */
#define guest_test_mem(name, insn)					\
({									\
	u64 val = -1ull, ex_val = -1ull;				\
									\
	asm volatile(insn :: "a"(&ex_val) : "memory");			\
	__GUEST_ASSERT(ex_val >> 16 == 0xffffffffffffull,		\
		       "CPU wrote 0x%lx for %s", ex_val, name);		\
	asm volatile(KVM_FEP insn :: "a"(&val) : "memory");		\
	__GUEST_ASSERT(val == ex_val, "Wanted 0x%lx for %s, got 0x%lx",	\
		       ex_val, name, val);				\
})

#define guest_test_reg(name, insn)					\
({									\
	u64 val = -1ull, ex_val = -1ull;				\
									\
	asm volatile(insn : "+a"(ex_val));				\
	asm volatile(KVM_FEP insn : "+a"(val));				\
	__GUEST_ASSERT(val == ex_val, "Wanted 0x%lx for %s, got 0x%lx",	\
		       ex_val, name, val);				\
})

/*
 * Store to the last two bytes of a page whose next page isn't present.  The
 * CPU doesn't fault, so the emulator must not access the next page either.
 */
#define guest_test_page_end(name, insn, p)				\
({									\
	u16 ex_val;							\
	u8 vector;							\
									\
	WRITE_ONCE(*(p), 0xffff);					\
	asm volatile(insn :: "a"(p) : "memory");			\
	ex_val = READ_ONCE(*(p));					\
									\
	WRITE_ONCE(*(p), 0xffff);					\
	vector = kvm_asm_safe_fep(insn, "a"(p));			\
	barrier();							\
	__GUEST_ASSERT(!vector, "Wanted no exception for %s, got %u",	\
		       name, vector);					\
	__GUEST_ASSERT(READ_ONCE(*(p)) == ex_val,			\
		       "Wanted 0x%x for %s, got 0x%x",			\
		       ex_val, name, READ_ONCE(*(p)));			\
})

#define guest_test(osz, p)						\
do {									\
	guest_test_mem(#osz " MOV_ES", osz MOV_ES_MEM);			\
	guest_test_mem(#osz " SLDT", osz SLDT_MEM);			\
	guest_test_mem(#osz " STR", osz STR_MEM);			\
	guest_test_reg(#osz " MOV_ES", osz MOV_ES_REG);			\
	guest_test_reg(#osz " SLDT", osz SLDT_REG);			\
	guest_test_reg(#osz " STR", osz STR_REG);			\
	guest_test_page_end(#osz " MOV_ES", osz MOV_ES_MEM, p);		\
	guest_test_page_end(#osz " SLDT", osz SLDT_MEM, p);		\
	guest_test_page_end(#osz " STR", osz STR_MEM, p);		\
} while (0)

static void guest_code(u16 *page_end)
{
	guest_test(OSZ16, page_end);
	guest_test(OSZ32, page_end);
	guest_test(OSZ64, page_end);
	GUEST_DONE();
}

int main(int argc, char *argv[])
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;
	gva_t gva;

	TEST_REQUIRE(is_forced_emulation_enabled);

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);

	gva = vm_alloc_pages(vm, 2);
	*vm_get_pte(vm, gva + PAGE_SIZE) &= ~PTE_PRESENT_MASK(&vm->mmu);
	vcpu_args_set(vcpu, 1, gva + PAGE_SIZE - 2);

	vcpu_run(vcpu);
	switch (get_ucall(vcpu, &uc)) {
	case UCALL_DONE:
		break;
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
		break;
	default:
		TEST_FAIL("Unexpected ucall: %lu", uc.cmd);
	}

	kvm_vm_free(vm);
	return 0;
}
