// SPDX-License-Identifier: GPL-2.0
/*
 * pkvm_exceptions - debug exceptions and a virtual SError in a protected VM.
 *
 * Copyright (C) 2026 Google LLC
 * Author: Fuad Tabba <fuad.tabba@linux.dev>
 */

#include "kvm_util.h"
#include "pkvm.h"
#include "processor.h"
#include "test_util.h"

/* Debug register programming bits, as debug-exceptions.c has them. */
#define DBGBCR_LEN8	(0xff << 5)
#define DBGBCR_EXEC	(0x0 << 3)
#define DBGBCR_EL1	(0x1 << 1)
#define DBGBCR_E	(0x1 << 0)

#define DBGWCR_LEN8	(0xff << 5)
#define DBGWCR_RD	(0x1 << 3)
#define DBGWCR_WR	(0x2 << 3)
#define DBGWCR_EL1	(0x1 << 1)
#define DBGWCR_E	(0x1 << 0)

#define SPSR_SS		(1 << 21)

#define NR_STEPS	3

enum { CMD_INJECT_SERROR, CMD_CHECK_SERROR };

extern unsigned char hw_bp, ss_start;

static volatile u64 ex_pc, ex_addr;
static volatile u64 ss_addr[NR_STEPS + 1];
static volatile int ss_idx;
static volatile char write_data;
static volatile bool serror_taken;

static bool debug_exposed;

/* Masks debug on return so the breakpointed instruction runs. */
static void hw_bp_handler(struct ex_regs *regs)
{
	ex_pc = regs->pc;
	regs->pstate |= PSR_D_BIT;
}

/* Records FAR, the accessed address, and masks debug on return so the access completes. */
static void wp_handler(struct ex_regs *regs)
{
	ex_pc = regs->pc;
	ex_addr = read_sysreg(far_el1);
	regs->pstate |= PSR_D_BIT;
}

/* Records the stepped PC and sets SPSR.SS so that the next instruction is stepped too. */
static void ss_handler(struct ex_regs *regs)
{
	__GUEST_ASSERT(ss_idx <= NR_STEPS, "step %d past the stepped range", ss_idx);
	ss_addr[ss_idx++] = regs->pc;
	regs->pstate |= SPSR_SS;
}

static void reset_debug_state(void)
{
	asm volatile("msr daifset, #8");

	/* Clear the OS lock and double lock so debug exceptions are permitted. */
	write_sysreg(0, osdlr_el1);
	write_sysreg(0, oslar_el1);
	isb();

	write_sysreg(0, mdscr_el1);
	write_sysreg(0, dbgbcr0_el1);
	write_sysreg(0, dbgbvr0_el1);
	write_sysreg(0, dbgwcr0_el1);
	write_sysreg(0, dbgwvr0_el1);
	isb();

	ex_pc = 0;
	ex_addr = 0;
}

/* A zero DebugVer means EL2 hides self-hosted debug, so the case has nothing to test. */
static bool guest_debug_exposed(void)
{
	bool exposed = SYS_FIELD_GET(ID_AA64DFR0_EL1, DebugVer, read_sysreg(id_aa64dfr0_el1));

	GUEST_SYNC(exposed);
	return exposed;
}

static void enable_monitor_debug(void)
{
	asm volatile("msr daifclr, #8");
	write_sysreg(read_sysreg(mdscr_el1) | MDSCR_EL1_KDE | MDSCR_EL1_MDE, mdscr_el1);
	isb();
}

static void guest_hw_breakpoint(void)
{
	pkvm_guest_init();
	if (!guest_debug_exposed())
		GUEST_DONE();

	reset_debug_state();
	write_sysreg(DBGBCR_LEN8 | DBGBCR_EXEC | DBGBCR_EL1 | DBGBCR_E, dbgbcr0_el1);
	write_sysreg((u64)&hw_bp, dbgbvr0_el1);
	enable_monitor_debug();
	asm volatile("hw_bp: nop");
	GUEST_ASSERT_EQ(ex_pc, (u64)&hw_bp);

	reset_debug_state();
	GUEST_DONE();
}

static void guest_watchpoint(void)
{
	pkvm_guest_init();
	if (!guest_debug_exposed())
		GUEST_DONE();

	reset_debug_state();
	write_sysreg(DBGWCR_LEN8 | DBGWCR_RD | DBGWCR_WR | DBGWCR_EL1 | DBGWCR_E, dbgwcr0_el1);
	/*
	 * BAS = 0xff watches all eight bytes only from a doubleword-aligned DBGWVR.
	 * FAR still holds the byte's address.
	 */
	write_sysreg((u64)&write_data & ~7UL, dbgwvr0_el1);
	enable_monitor_debug();
	write_data = 'x';
	GUEST_ASSERT_EQ(write_data, 'x');
	GUEST_ASSERT_EQ(ex_addr, (u64)&write_data);

	reset_debug_state();
	GUEST_DONE();
}

static void guest_single_step(void)
{
	pkvm_guest_init();
	if (!guest_debug_exposed())
		GUEST_DONE();

	reset_debug_state();
	write_sysreg(read_sysreg(mdscr_el1) | MDSCR_EL1_KDE | MDSCR_EL1_SS, mdscr_el1);
	isb();
	ss_idx = 0;
	/* Unmasking makes the step active-pending, so the first one is taken at ss_start. */
	asm volatile("msr daifclr, #8\n"
		     "ss_start:\n"
		     "mrs x0, esr_el1\n"
		     "add x0, x0, #1\n"
		     "msr daifset, #8\n"
		     : : : "x0");
	GUEST_ASSERT_EQ(ss_addr[0], (u64)&ss_start);
	GUEST_ASSERT_EQ(ss_addr[1], (u64)&ss_start + 4);
	GUEST_ASSERT_EQ(ss_addr[2], (u64)&ss_start + 8);

	reset_debug_state();
	GUEST_DONE();
}

static void serror_handler(struct ex_regs *regs)
{
	GUEST_ASSERT_EQ(ESR_ELx_EC(read_sysreg(esr_el1)), ESR_ELx_EC_SERROR);
	serror_taken = true;
}

/*
 * The guest sees the injected SError in ISR_EL1.A while PSTATE.A masks it, and
 * takes it on unmasking. EL2 has to deliver it through HCR_EL2.VSE, because the
 * host can't read a protected guest's PSTATE.A for serror_is_masked().
 */
static void guest_serror(void)
{
	pkvm_guest_init();

	GUEST_SYNC(CMD_INJECT_SERROR);
	GUEST_ASSERT(read_sysreg(isr_el1) & ISR_EL1_A);
	GUEST_ASSERT(!serror_taken);

	local_serror_enable();
	isb();
	local_serror_disable();

	GUEST_ASSERT(serror_taken);
	GUEST_SYNC(CMD_CHECK_SERROR);
	GUEST_DONE();
}

static void serror_sync(struct kvm_vcpu *vcpu, struct ucall *uc)
{
	struct kvm_vcpu_events events = {};

	switch (uc->args[1]) {
	case CMD_INJECT_SERROR:
		events.exception.serror_pending = true;
		vcpu_events_set(vcpu, &events);
		memset(&events, 0, sizeof(events));
		vcpu_events_get(vcpu, &events);
		TEST_ASSERT(events.exception.serror_pending, "vSError not pending after injection");
		break;
	case CMD_CHECK_SERROR:
		vcpu_events_get(vcpu, &events);
		TEST_ASSERT(!events.exception.serror_pending, "vSError still pending once taken");
		break;
	}
}

static void test_serror(void)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;

	vm = pkvm_vm_create_with_one_vcpu(&vcpu, guest_serror);
	vm_install_exception_handler(vm, VECTOR_ERROR_CURRENT, serror_handler);
	pkvm_run_loop(vcpu, serror_sync);
	kvm_vm_free(vm);
}

static void debug_sync(struct kvm_vcpu *vcpu, struct ucall *uc)
{
	debug_exposed = uc->args[1];
}

static void run_debug_guest(void *guest_code, int ec, handler_fn handler, const char *name)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;

	vm = pkvm_vm_create_with_one_vcpu(&vcpu, guest_code);
	vm_install_sync_handler(vm, VECTOR_SYNC_CURRENT, ec, handler);
	pkvm_run_loop(vcpu, debug_sync);
	kvm_vm_free(vm);

	if (debug_exposed)
		ksft_test_result_pass("%s\n", name);
	else
		ksft_test_result_skip("%s: self-hosted debug not exposed to protected guests\n",
				      name);
}

int main(void)
{
	TEST_REQUIRE(pkvm_supported());

	ksft_print_header();
	ksft_set_plan(4);

	run_debug_guest(guest_hw_breakpoint, ESR_ELx_EC_BREAKPT_CUR, hw_bp_handler,
			"hardware breakpoint");
	run_debug_guest(guest_watchpoint, ESR_ELx_EC_WATCHPT_CUR, wp_handler, "watchpoint");
	run_debug_guest(guest_single_step, ESR_ELx_EC_SOFTSTP_CUR, ss_handler, "single step");

	test_serror();
	ksft_test_result_pass("virtual SError taken on unmasking\n");

	ksft_finished();
}
