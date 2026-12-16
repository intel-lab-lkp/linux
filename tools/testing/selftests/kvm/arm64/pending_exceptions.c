// SPDX-License-Identifier: GPL-2.0-only
/*
 * pending_exceptions - Test that an exception userspace injects with
 * KVM_SET_VCPU_EVENTS is taken exactly once, at the right place, whatever
 * userspace does before the vcpu runs again.
 *
 * Each case is one combination of:
 *
 *   kind:    an SError or a synchronous external data abort (SEA)
 *   context: EL1 of a VM without EL2, vEL2, or L2 with the exception routed
 *            to L1 (HCR_EL2.{AMO,TEA}) or delivered to L2
 *   masking: SErrors masked or unmasked (PSTATE.A) when the vcpu exits, and
 *            for a VM without EL2 also masked with SCTLR2_EL1.NMEA set
 *   exit:    the exit that userspace injects on: a ucall (an MMIO write) or
 *            an MMIO read that userspace completes
 *   op:      what userspace does before the next KVM_RUN: nothing, two
 *            KVM_RUN calls with immediate_exit, a KVM_GET/SET_VCPU_EVENTS
 *            round trip, or a KVM_GET/SET_ONE_REG round trip of every
 *            register
 *
 * After the injection the guest unmasks SErrors twice and finishes.  The
 * exception must have been taken once, at the expected exception level and
 * vector, with the expected ESR.
 *
 * An SError injected on an MMIO read whose entry KVM emulates (a vCPU with
 * EL2 and SErrors unmasked, or an SError routed to L1) cancels the read: the
 * SError is taken on the load, which runs again.  A masked SError lets the
 * read complete, and is taken later; NMEA doesn't unmask the virtual SError
 * that a VM without EL2 gets.  A VM without EL2 and SErrors unmasked may see
 * either: the vcpu runs the load with the virtual SError pending, and the
 * architecture doesn't say which of the two exceptions is taken first
 * (R_RBZYL).  The read must run again only when the SError was taken on it.
 */
#include <sys/wait.h>

#include <asm/sysreg.h>

#include "kvm_util.h"
#include "processor.h"
#include "test_util.h"
#include "ucall.h"

#define MMIO_ADDR		0x8000000ULL
#define MMIO_DATA		0x5a5a5a5a5a5a5a5aULL
#define SERROR_ISS		(ESR_ELx_ISV | 0x1d1ed)

enum kind { SERROR, SEA, NR_KINDS };
enum context { L1_EL1, L1_EL2, L2_TO_L1, L2_TO_L2, NR_CONTEXTS };
enum mask { UNMASKED, MASKED, MASKED_NMEA, NR_MASKS };
enum exit { EXIT_UCALL, EXIT_MMIO_READ, NR_EXITS };
enum op { OP_NONE, OP_IMMEDIATE_EXIT, OP_EVENTS, OP_ONE_REG, NR_OPS };

static const char * const kind_name[] = { "SError", "SEA" };
static const char * const context_name[] = { "EL1", "vEL2", "L2 to L1", "L2 to L2" };
static const char * const mask_name[] = { "unmasked", "masked", "masked with NMEA" };
static const char * const exit_name[] = { "ucall", "MMIO read" };
static const char * const op_name[] = { "nothing", "immediate_exit", "events round trip",
					"ONE_REG round trip" };

/* The case, set by userspace */
static int g_context, g_masked, g_exit;
static u64 l2_stack_top;

/* What the guest saw */
static int taken;
static u64 taken_el, taken_lower, taken_esr, taken_elr;
static u64 loaded;

static void record(struct ex_regs *regs, bool lower)
{
	WRITE_ONCE(taken, READ_ONCE(taken) + 1);
	WRITE_ONCE(taken_el, get_current_el());
	WRITE_ONCE(taken_lower, lower);
	WRITE_ONCE(taken_esr, read_sysreg(esr_el1));
	WRITE_ONCE(taken_elr, regs->pc);
}

static void serror_current(struct ex_regs *regs)
{
	record(regs, false);
}

static void serror_lower(struct ex_regs *regs)
{
	record(regs, true);
}

extern char mmio_load[];

/*
 * An abort injected on the MMIO read replaces the read, so skip it.  On a
 * ucall the library has already completed the write, and the abort is taken
 * on the next instruction.
 */
static void skip_aborted_load(struct ex_regs *regs)
{
	if (regs->pc == (u64)mmio_load)
		regs->pc += 4;
}

static void sea_current(struct ex_regs *regs)
{
	record(regs, false);
	skip_aborted_load(regs);
}

static void sea_lower(struct ex_regs *regs)
{
	record(regs, true);
	skip_aborted_load(regs);
}

/* The code that exits to userspace, in the context under test */
static void body(void)
{
	if (g_masked == MASKED_NMEA)
		write_sysreg_s(read_sysreg_s(SYS_SCTLR2_EL1) | SCTLR2_EL1_NMEA, SYS_SCTLR2_EL1);
	if (g_masked != UNMASKED)
		local_serror_disable();
	else
		local_serror_enable();
	isb();

	if (g_exit == EXIT_UCALL) {
		GUEST_SYNC(0);
	} else {
		u64 val = 0;

		asm volatile(".global mmio_load\n"
			     "mmio_load: ldr %0, [%1]"
			     : "+r" (val) : "r" (MMIO_ADDR) : "memory");
		WRITE_ONCE(loaded, val);
	}

	/* Give a pending SError, and a second one if there is one, a chance */
	local_serror_enable();
	isb();
	local_serror_disable();
	local_serror_enable();
	isb();
	local_serror_disable();

	GUEST_DONE();
}

/*
 * Run L2 at EL1 on the test's stage 1, with no stage 2 of L1's own, and with
 * SErrors and external aborts routed to L1 or not.  With E2H=1 the _EL1
 * accessors reach the EL2 registers and the _EL12 accessors the EL1 ones.
 */
static void enter_l2(void)
{
	u64 hcr = read_sysreg(hcr_el2) & ~(HCR_EL2_TGE | HCR_EL2_VM | HCR_EL2_AMO | HCR_EL2_TEA);

	if (g_context == L2_TO_L1)
		hcr |= HCR_EL2_AMO | HCR_EL2_TEA;

	write_sysreg_s(read_sysreg(sctlr_el1), SYS_SCTLR_EL12);
	write_sysreg_s(read_sysreg(tcr_el1), SYS_TCR_EL12);
	write_sysreg_s(read_sysreg(ttbr0_el1), SYS_TTBR0_EL12);
	write_sysreg_s(read_sysreg(mair_el1), SYS_MAIR_EL12);
	write_sysreg_s(read_sysreg(cpacr_el1), SYS_CPACR_EL12);
	write_sysreg_s(read_sysreg(vbar_el1), SYS_VBAR_EL12);
	write_sysreg(l2_stack_top, sp_el1);
	write_sysreg(0, vttbr_el2);
	write_sysreg(hcr, hcr_el2);
	isb();

	write_sysreg(PSR_MODE_EL1h | PSR_F_BIT | PSR_I_BIT | PSR_A_BIT | PSR_D_BIT, spsr_el2);
	write_sysreg((u64)body, elr_el2);
	asm volatile("eret");
	GUEST_FAIL("eret to L2 returned");
}

static void guest_code(void)
{
	if (g_context == L2_TO_L1 || g_context == L2_TO_L2)
		enter_l2();

	/* As a guest hypervisor runs: SErrors at EL2 are only taken with AMO */
	if (g_context == L1_EL2) {
		write_sysreg(read_sysreg(hcr_el2) | HCR_EL2_AMO, hcr_el2);
		isb();
	}
	body();
}

struct expect {
	u64 el;
	bool lower;
	u64 ec;
};

/*
 * Without RAS, HCR_EL2.TEA is RES0 and an external abort from L2 stays in L2.
 */
static struct expect expected(int kind, int context, bool ras)
{
	struct expect e = { .el = 1 };

	if (context == L1_EL2) {
		e.el = 2;
	} else if (context == L2_TO_L1 && (kind == SERROR || ras)) {
		e.el = 2;
		e.lower = true;
	}
	if (kind == SERROR)
		e.ec = ESR_ELx_EC_SERROR;
	else
		e.ec = e.lower ? ESR_ELx_EC_DABT_LOW : ESR_ELx_EC_DABT_CUR;
	return e;
}

enum read_outcome { READ_COMPLETES, READ_DROPPED, READ_EITHER };

/* What an SError injected on an MMIO read does to the read */
static int read_outcome(int context, int masked)
{
	if (context == L2_TO_L1)
		return READ_DROPPED;
	if (masked != UNMASKED)
		return READ_COMPLETES;
	return context == L1_EL1 ? READ_EITHER : READ_DROPPED;
}

static bool vcpu_has_nmea(struct kvm_vcpu *vcpu)
{
	u64 pfr1 = vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_ID_AA64PFR1_EL1));
	u64 mmfr3 = vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_ID_AA64MMFR3_EL1));

	return SYS_FIELD_GET(ID_AA64PFR1_EL1, DF2, pfr1) &&
	       SYS_FIELD_GET(ID_AA64MMFR3_EL1, SCTLRX, mmfr3);
}

static bool vcpu_has_ras(struct kvm_vcpu *vcpu)
{
	u64 pfr0 = vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_ID_AA64PFR0_EL1));

	return SYS_FIELD_GET(ID_AA64PFR0_EL1, RAS, pfr0);
}

static void one_reg_round_trip(struct kvm_vcpu *vcpu)
{
	struct kvm_reg_list *list = vcpu_get_reg_list(vcpu);
	u8 val[256];
	struct kvm_one_reg reg = { .addr = (u64)val };
	u64 i;

	for (i = 0; i < list->n; i++) {
		reg.id = list->reg[i];
		if (KVM_REG_SIZE(reg.id) > sizeof(val) ||
		    __vcpu_ioctl(vcpu, KVM_GET_ONE_REG, &reg))
			continue;
		/* Registers that can't be written after the first run fail */
		__vcpu_ioctl(vcpu, KVM_SET_ONE_REG, &reg);
	}
	free(list);
}

/* KVM_RUN, and the ucall it stopped on, or -1 with the reason in buf */
static int run(struct kvm_vcpu *vcpu, struct ucall *uc, char *buf, size_t len)
{
	struct kvm_run *r = vcpu->run;
	int cmd;

	if (__vcpu_run(vcpu)) {
		snprintf(buf, len, "KVM_RUN failed, errno %d", errno);
		return -1;
	}
	if (r->exit_reason == KVM_EXIT_MMIO && r->mmio.phys_addr != vcpu->vm->ucall_mmio_addr)
		return UCALL_NONE;

	cmd = get_ucall(vcpu, uc);
	if (cmd == UCALL_ABORT) {
		snprintf(buf, len, "guest assert: %.200s", (const char *)uc->buffer);
		return -1;
	}
	if (cmd == UCALL_UNHANDLED) {
		snprintf(buf, len, "unhandled exception, vector %lu, ec 0x%lx%s, pc 0x%lx",
			 uc->args[0], uc->args[1], uc->args[2] ? "" : " (not valid)",
			 (unsigned long)vcpu_get_reg(vcpu, ARM64_CORE_REG(regs.pc)));
		return -1;
	}
	return cmd;
}

static void describe_exit(struct kvm_vcpu *vcpu, char *buf, size_t len, const char *what)
{
	struct kvm_run *r = vcpu->run;

	snprintf(buf, len, "%s: exit reason %u, MMIO %s 0x%llx, pc 0x%lx", what, r->exit_reason,
		 r->mmio.is_write ? "write to" : "read from", r->mmio.phys_addr,
		 (unsigned long)vcpu_get_reg(vcpu, ARM64_CORE_REG(regs.pc)));
}

#define SKIPPED		((const char *)1)

/* Returns NULL on success, SKIPPED, or why the case failed */
static const char *run_case(int kind, int context, int masked, int exit_kind, int op,
			    char *buf, size_t len)
{
	struct kvm_vcpu_events events = {};
	struct kvm_vcpu_init init;
	struct kvm_vcpu *vcpu;
	struct expect e;
	struct kvm_vm *vm;
	struct ucall uc;
	bool ras;
	gva_t stack;
	u64 exit_pc;
	int cmd, reads = 1;

	vm = vm_create(1);
	kvm_get_default_vcpu_target(vm, &init);
	if (context == L1_EL1)
		init.features[0] &= ~BIT(KVM_ARM_VCPU_HAS_EL2);
	else
		init.features[0] |= BIT(KVM_ARM_VCPU_HAS_EL2);
	vcpu = aarch64_vcpu_add(vm, 0, &init, guest_code);
	kvm_arch_vm_finalize_vcpus(vm);
	ras = vcpu_has_ras(vcpu);
	e = expected(kind, context, ras);
	if (masked == MASKED_NMEA && !vcpu_has_nmea(vcpu)) {
		kvm_vm_free(vm);
		return SKIPPED;
	}

	vm_init_descriptor_tables(vm);
	vcpu_init_descriptor_tables(vcpu);
	vm_install_exception_handler(vm, VECTOR_ERROR_CURRENT, serror_current);
	vm_install_exception_handler(vm, VECTOR_ERROR_LOWER_64, serror_lower);
	vm_install_sync_handler(vm, VECTOR_SYNC_CURRENT, ESR_ELx_EC_DABT_CUR, sea_current);
	vm_install_sync_handler(vm, VECTOR_SYNC_LOWER_64, ESR_ELx_EC_DABT_LOW, sea_lower);
	virt_map(vm, MMIO_ADDR, MMIO_ADDR, 1);

	stack = vm_alloc(vm, 4 * vm->page_size, KVM_UTIL_MIN_VADDR);
	l2_stack_top = stack + 4 * vm->page_size;
	g_context = context;
	g_masked = masked;
	g_exit = exit_kind;
	sync_global_to_guest(vm, l2_stack_top);
	sync_global_to_guest(vm, g_context);
	sync_global_to_guest(vm, g_masked);
	sync_global_to_guest(vm, g_exit);

	/* Run to the exit that userspace injects on */
	cmd = run(vcpu, &uc, buf, len);
	if (cmd < 0)
		goto fail;
	if (exit_kind == EXIT_UCALL) {
		if (cmd != UCALL_SYNC) {
			describe_exit(vcpu, buf, len, "no ucall before the injection");
			goto fail;
		}
	} else {
		if (cmd != UCALL_NONE || vcpu->run->exit_reason != KVM_EXIT_MMIO ||
		    vcpu->run->mmio.is_write || vcpu->run->mmio.phys_addr != MMIO_ADDR) {
			describe_exit(vcpu, buf, len, "expected an MMIO read");
			goto fail;
		}
		memcpy(vcpu->run->mmio.data, &(u64){ MMIO_DATA }, sizeof(u64));
	}
	exit_pc = vcpu_get_reg(vcpu, ARM64_CORE_REG(regs.pc));

	if (kind == SERROR) {
		events.exception.serror_pending = true;
		if (ras) {
			events.exception.serror_has_esr = true;
			events.exception.serror_esr = SERROR_ISS;
		}
	} else {
		events.exception.ext_dabt_pending = true;
	}
	vcpu_events_set(vcpu, &events);

	switch (op) {
	case OP_IMMEDIATE_EXIT:
		vcpu_run_complete_io(vcpu);
		vcpu_run_complete_io(vcpu);
		break;
	case OP_EVENTS:
		vcpu_events_get(vcpu, &events);
		vcpu_events_set(vcpu, &events);
		break;
	case OP_ONE_REG:
		one_reg_round_trip(vcpu);
		break;
	}

	cmd = run(vcpu, &uc, buf, len);
	if (cmd < 0)
		goto fail;

	/* The read again, after an SError that cancelled it */
	if (cmd == UCALL_NONE && exit_kind == EXIT_MMIO_READ && kind == SERROR &&
	    vcpu->run->exit_reason == KVM_EXIT_MMIO && !vcpu->run->mmio.is_write &&
	    vcpu->run->mmio.phys_addr == MMIO_ADDR) {
		reads++;
		memcpy(vcpu->run->mmio.data, &(u64){ MMIO_DATA }, sizeof(u64));
		cmd = run(vcpu, &uc, buf, len);
		if (cmd < 0)
			goto fail;
	}

	if (cmd != UCALL_DONE) {
		describe_exit(vcpu, buf, len, "expected the guest to finish");
		sync_global_from_guest(vm, taken);
		sync_global_from_guest(vm, taken_elr);
		snprintf(buf + strlen(buf), len - strlen(buf),
			 "; taken %d times, last ELR 0x%lx, the exit was at 0x%lx", taken,
			 (unsigned long)taken_elr, (unsigned long)exit_pc);
		goto fail;
	}

	sync_global_from_guest(vm, taken);
	sync_global_from_guest(vm, taken_el);
	sync_global_from_guest(vm, taken_lower);
	sync_global_from_guest(vm, taken_esr);
	sync_global_from_guest(vm, taken_elr);
	sync_global_from_guest(vm, loaded);

	if (taken != 1) {
		snprintf(buf, len, "taken %d times", taken);
		goto fail;
	}
	if (taken_el != e.el || taken_lower != e.lower) {
		snprintf(buf, len, "taken at EL%lu from %s, expected EL%lu from %s",
			 (unsigned long)taken_el, taken_lower ? "a lower EL" : "the same EL",
			 (unsigned long)e.el, e.lower ? "a lower EL" : "the same EL");
		goto fail;
	}
	if (ESR_ELx_EC(taken_esr) != e.ec) {
		snprintf(buf, len, "ESR 0x%lx, expected EC 0x%lx", (unsigned long)taken_esr,
			 (unsigned long)e.ec);
		goto fail;
	}
	if (kind == SERROR && ras && (taken_esr & ESR_ELx_ISS_MASK) != SERROR_ISS) {
		snprintf(buf, len, "ESR 0x%lx, expected ISS 0x%lx", (unsigned long)taken_esr,
			 (unsigned long)SERROR_ISS);
		goto fail;
	}
	if (kind == SERROR && exit_kind == EXIT_MMIO_READ) {
		int outcome = read_outcome(context, masked);
		bool on_load = taken_elr == exit_pc;

		if (reads != (on_load ? 2 : 1) ||
		    (outcome != READ_EITHER && on_load != (outcome == READ_DROPPED))) {
			snprintf(buf, len,
				 "the read ran %d times, SError at 0x%lx, load at 0x%lx, expected %s",
				 reads, (unsigned long)taken_elr, (unsigned long)exit_pc,
				 outcome == READ_DROPPED ? "it dropped" :
				 outcome == READ_COMPLETES ? "it completed" : "either");
			goto fail;
		}
		if (loaded != MMIO_DATA) {
			snprintf(buf, len, "the read returned 0x%lx", (unsigned long)loaded);
			goto fail;
		}
	}

	/* The abort replaces the access the vcpu exited on */
	if (kind == SEA && taken_elr != exit_pc) {
		snprintf(buf, len, "ELR 0x%lx, the exit was at 0x%lx", (unsigned long)taken_elr,
			 (unsigned long)exit_pc);
		goto fail;
	}
	if (kind == SEA && (taken_esr & ESR_ELx_FSC_TYPE) != ESR_ELx_FSC_EXTABT) {
		snprintf(buf, len, "ESR 0x%lx, expected an external abort",
			 (unsigned long)taken_esr);
		goto fail;
	}

	kvm_vm_free(vm);
	return NULL;
fail:
	kvm_vm_free(vm);
	return buf;
}

/*
 * Runs one case in a child, so that a library assert in one case doesn't stop
 * the others.
 */
static void test_case(int kind, int context, int masked, int exit_kind, int op, bool el2)
{
	char name[128], buf[512];
	const char *err;
	int status;
	pid_t pid;

	snprintf(name, sizeof(name), "%s in %s, %s, after a %s, then %s",
		 kind_name[kind], context_name[context],
		 kind == SEA ? "-" : mask_name[masked],
		 exit_name[exit_kind], op_name[op]);

	if (context != L1_EL1 && !el2) {
		ksft_test_result_skip("%s: no EL2\n", name);
		return;
	}

	fflush(stdout);
	pid = fork();
	TEST_ASSERT(pid >= 0, "fork() failed");
	if (!pid) {
		err = run_case(kind, context, masked, exit_kind, op, buf, sizeof(buf));
		if (err == SKIPPED)
			_exit(KSFT_SKIP);
		if (err)
			printf("# %s: %s\n", name, err);
		fflush(stdout);
		_exit(err ? 1 : 0);
	}

	waitpid(pid, &status, 0);
	if (WIFEXITED(status) && !WEXITSTATUS(status))
		ksft_test_result_pass("%s\n", name);
	else if (WIFEXITED(status) && WEXITSTATUS(status) == KSFT_SKIP)
		ksft_test_result_skip("%s: no FEAT_DoubleFault2 and FEAT_SCTLR2\n", name);
	else if (WIFEXITED(status))
		ksft_test_result_fail("%s\n", name);
	else
		ksft_test_result_fail("%s: killed by signal %d\n", name,
				      WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

/* NMEA only for a VM without EL2, where the SError is a virtual one */
static int nr_masks(int kind, int context)
{
	if (kind != SERROR)
		return 1;
	return context == L1_EL1 ? NR_MASKS : MASKED_NMEA;
}

int main(void)
{
	int kind, context, masked, exit_kind, op, n = 0;
	bool el2 = test_supports_el2();

	/* Masking only matters for an SError */
	for (context = 0; context < NR_CONTEXTS; context++)
		for (kind = 0; kind < NR_KINDS; kind++)
			n += nr_masks(kind, context) * NR_EXITS * NR_OPS;

	ksft_print_header();
	ksft_set_plan(n);

	for (context = 0; context < NR_CONTEXTS; context++) {
		for (kind = 0; kind < NR_KINDS; kind++) {
			for (masked = (kind == SERROR ? UNMASKED : MASKED);
			     masked < (kind == SERROR ? nr_masks(kind, context) : MASKED + 1);
			     masked++) {
				for (exit_kind = 0; exit_kind < NR_EXITS; exit_kind++) {
					for (op = 0; op < NR_OPS; op++)
						test_case(kind, context, masked,
							  exit_kind, op, el2);
				}
			}
		}
	}

	ksft_finished();
}
